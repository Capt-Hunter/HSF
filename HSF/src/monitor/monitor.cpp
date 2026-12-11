// HSF Monitor: the pop-out window. A small program of its own that shows what HSF measures in a game and how busy the PC is, on any monitor, and
// has HSF's main controls.
//
// It talks with HSF through shared memory only (../monitor_link.h): it never opens the game's process, hooks nothing and loads nothing into it.
// A click on a control asks HSF, and the window shows what HSF then says it uses. The PC's numbers are in pc_stats.cpp.
// The window is drawn by the processor (Direct2D's software target, then a plain copy to the window), so it takes nothing from the graphics
// card and other programs' overlays (RTSS, Steam) do not attach to it. A click on it does not take the focus from the game.
//
// hsf-monitor.exe                   opens the window, or brings the open one to the front
// hsf-monitor.exe --picture <file>  writes the window as a .bmp and ends (for tests): [--width <pixels>] [--height <pixels>] [--full] [--more]
//                                   [--controls] [--seconds <of graph>]
#include <windows.h>
#include <windowsx.h>

#include <d2d1.h>
#include <dwrite_3.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../monitor_link.h"
#include "monitor_res.h"
#include "pc_stats.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace link = hsf::monitor;

constexpr const wchar_t* CLASS_NAME = hsf::monitor::WINDOW_CLASS;
constexpr const wchar_t* TITLE = L"HSF Monitor";

constexpr float PAD = 16.f;
constexpr uint64_t QUIET_MS = 2000;  // no new numbers for this long: the game is paused, loading or minimised

// The colours that carry meaning are HSF's menu's and stay as they are. The panel and the accent are the player's (HSF's COLOURS section).
constexpr uint32_t TEXT = 0xE8ECE6, DIM = 0x9AA69F, RED = 0xF05246, AMBER = 0xFFB428;

struct Look {
  uint32_t panel = 0, accent = 0, border = 0, line = 0, lane = 0;
  bool hud = true;  // the HUD digits, else the segment ones
  void SetColours(uint32_t panel_rgb, uint32_t accent_rgb) {
    panel = panel_rgb & 0xFFFFFF;
    accent = accent_rgb & 0xFFFFFF;
    // The same steps from the panel's colour as in HSF's menu (ui.cpp, ThemeApply).
    const auto lighter = [&](uint32_t r, uint32_t g, uint32_t b) {
      return std::min((panel >> 16) + r, 255u) << 16 | std::min((panel >> 8 & 255u) + g, 255u) << 8 | std::min((panel & 255u) + b, 255u);
    };
    border = lighter(54, 62, 56);
    line = lighter(30, 36, 32);
    lane = lighter(9, 11, 10);
  }
  Look() { SetColours(link::COLOURS[0][0], link::COLOURS[0][1]); }
} g_look;

// ---- Drawing ----

struct Canvas {
  ComPtr<ID2D1Factory> d2d;
  ComPtr<IDWriteFactory5> dwrite;
  ComPtr<IDWriteInMemoryFontFileLoader> loader;
  ComPtr<IDWriteFontCollection1> fonts;
  ComPtr<ID2D1DCRenderTarget> target;
  ComPtr<ID2D1SolidColorBrush> brush;
  ComPtr<ID2D1StrokeStyle> dots;
  HDC dc = nullptr;
  HBITMAP bitmap = nullptr;
  void* pixels = nullptr;
  int width = 0, height = 0;
} g;

bool AddFont(IDWriteFontSetBuilder1* builder, int id) {
  const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
  if (found == nullptr) return false;
  const void* const data = LockResource(LoadResource(nullptr, found));
  ComPtr<IDWriteFontFile> file;
  return SUCCEEDED(g.loader->CreateInMemoryFontFileReference(g.dwrite.Get(), data, SizeofResource(nullptr, found), nullptr, &file)) &&
         SUCCEEDED(builder->AddFontFile(file.Get()));
}

bool StartDrawing() {
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g.d2d.GetAddressOf()))) return false;
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), reinterpret_cast<IUnknown**>(g.dwrite.GetAddressOf())))) return false;
  // Barlow Condensed from this program's own resources. Without it the window still works, in a Windows font.
  ComPtr<IDWriteFontSetBuilder1> builder;
  ComPtr<IDWriteFontSet> set;
  if (SUCCEEDED(g.dwrite->CreateInMemoryFontFileLoader(&g.loader)) && SUCCEEDED(g.dwrite->RegisterFontFileLoader(g.loader.Get())) &&
      SUCCEEDED(g.dwrite->CreateFontSetBuilder(&builder)) && AddFont(builder.Get(), IDR_FONT_REGULAR) && AddFont(builder.Get(), IDR_FONT_MEDIUM) &&
      SUCCEEDED(builder->CreateFontSet(&set)))
    g.dwrite->CreateFontCollectionFromFontSet(set.Get(), &g.fonts);
  const D2D1_RENDER_TARGET_PROPERTIES properties =
      D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
  if (FAILED(g.d2d->CreateDCRenderTarget(&properties, &g.target))) return false;
  if (FAILED(g.target->CreateSolidColorBrush(D2D1::ColorF(0), &g.brush))) return false;
  const float pattern[] = {1.f, 3.f};
  g.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.f, D2D1_DASH_STYLE_CUSTOM),
                           pattern, 2, &g.dots);
  g.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  g.dc = CreateCompatibleDC(nullptr);
  return g.dc != nullptr;
}

// The picture the window is copied from, `width` x `height` pixels.
bool SizeCanvas(int width, int height) {
  if (g.bitmap != nullptr && g.width == width && g.height == height) return true;
  BITMAPINFO info{};
  info.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
  void* pixels = nullptr;
  const HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
  if (bitmap == nullptr) return false;
  SelectObject(g.dc, bitmap);
  if (g.bitmap != nullptr) DeleteObject(g.bitmap);
  g.bitmap = bitmap;
  g.pixels = pixels;
  g.width = width;
  g.height = height;
  return true;
}

ID2D1SolidColorBrush* Colour(uint32_t rgb, float alpha = 1.f) {
  g.brush->SetColor(D2D1::ColorF(rgb, alpha));
  return g.brush.Get();
}

void Line(float x0, float y0, float x1, float y1, uint32_t rgb, float thick = 1.f, float alpha = 1.f) {
  g.target->DrawLine({x0, y0}, {x1, y1}, Colour(rgb, alpha), thick);
}

float Right();
void Dotted(float y) { g.target->DrawLine({PAD, y}, {Right(), y}, Colour(g_look.border), 1.f, g.dots.Get()); }

enum class At { left, centre, right };

// One line of text, ready to draw. `limit`: the most width it may take (0 = any), then it is cut with "...".
bool LayOut(const std::wstring& text, float size, bool medium, float limit, ComPtr<IDWriteTextLayout>* out, float* out_width, float* baseline) {
  ComPtr<IDWriteTextLayout>& layout = *out;
  ComPtr<IDWriteTextFormat> format;
  if (FAILED(g.dwrite->CreateTextFormat(g.fonts ? L"Barlow" : L"Segoe UI", g.fonts.Get(), medium ? DWRITE_FONT_WEIGHT_MEDIUM : DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_CONDENSED, size, L"en-us", &format)))
    return false;
  format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  if (FAILED(g.dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), 4000.f, 400.f, layout.ReleaseAndGetAddressOf()))) return false;
  ComPtr<IDWriteTextLayout1> spaced;
  if (SUCCEEDED(layout.As(&spaced))) spaced->SetCharacterSpacing(0.f, size > 24.f ? 0.f : 0.5f, 0.f, {0, static_cast<UINT32>(text.size())});
  DWRITE_TEXT_METRICS metrics{};
  layout->GetMetrics(&metrics);
  float width = metrics.widthIncludingTrailingWhitespace;
  if (limit > 0.f && width > limit) {
    ComPtr<IDWriteInlineObject> sign;
    g.dwrite->CreateEllipsisTrimmingSign(format.Get(), &sign);
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    layout->SetTrimming(&trimming, sign.Get());
    layout->SetMaxWidth(limit);
    layout->GetMetrics(&metrics);
    width = std::min(metrics.widthIncludingTrailingWhitespace, limit);
  }
  DWRITE_LINE_METRICS line{};
  UINT32 lines = 0;
  layout->GetLineMetrics(&line, 1, &lines);
  *out_width = width;
  *baseline = line.baseline;
  return true;
}

// Text with its baseline on `y`; returns its width. `limit`: the most width it may take, then it is cut with "...". `draw` false only measures.
float Text(const std::wstring& text, float x, float y, float size, uint32_t rgb, bool medium = false, At at = At::left, float limit = 0.f, bool draw = true) {
  if (text.empty()) return 0.f;
  // Laid out once and kept: the same few texts are drawn 20 times a second.
  struct Kept {
    ComPtr<IDWriteTextLayout> layout;
    float width = 0.f, baseline = 0.f;
  };
  static std::unordered_map<std::wstring, Kept> s_kept;
  if (s_kept.size() > 1500) s_kept.clear();
  wchar_t look[48];
  swprintf_s(look, L"|%.1f|%d|%.1f", size, medium ? 1 : 0, limit);
  Kept& kept = s_kept[text + look];
  if (kept.layout == nullptr && !LayOut(text, size, medium, limit, &kept.layout, &kept.width, &kept.baseline)) return 0.f;
  if (!draw) return kept.width;
  const float left = at == At::left ? x : at == At::right ? x - kept.width : x - kept.width * 0.5f;
  g.target->DrawTextLayout({left, y - kept.baseline}, kept.layout.Get(), Colour(rgb), D2D1_DRAW_TEXT_OPTIONS_NONE);
  return kept.width;
}

float TextWidth(const std::wstring& text, float size, bool medium = false) { return Text(text, 0.f, 0.f, size, 0, medium, At::left, 0.f, false); }

// Text in a thin outlined box, its left edge on `x` and its text's baseline on `y`; returns the box's width.
float Box(const std::wstring& text, float x, float y, float size, uint32_t rgb, bool draw = true) {
  const float side = size * 0.6f, width = TextWidth(text, size, true) + side * 2.f;
  if (!draw) return width;
  g.target->DrawRectangle({x + 0.5f, y - size * 0.95f, x + width - 0.5f, y + size * 0.26f}, Colour(rgb), 1.f);
  Text(text, x + side, y, size, rgb, true);
  return width;
}

// A big number whose digits stand `height` high on the baseline `y`; returns its width. In the player's number style: HSF's segment digits
// (ui.cpp, SegmentText) or the HUD font's.
float Number(const std::wstring& text, float x, float y, float height, uint32_t rgb, bool draw = true) {
  if (g_look.hud || text.find_first_not_of(L"0123456789OF.") != std::wstring::npos) return Text(text, x, y, height / 0.7f, rgb, true, At::left, 0.f, draw);
  static constexpr uint8_t SEGMENTS[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
  const float w = height * 0.48f, t = height * 0.105f, gap = t * 0.18f, mid = height * 0.5f, top = y - height;
  ID2D1SolidColorBrush* const brush = Colour(rgb);
  const float start = x;
  for (const wchar_t c : text) {
    if (c == L'.') {
      if (draw) g.target->FillRectangle({x, y - t, x + t, y}, brush);
      x += t * 2.3f;
      continue;
    }
    const uint8_t s = c == L'O' ? SEGMENTS[0] : c == L'F' ? 0x71 : SEGMENTS[c - L'0'];
    const auto bar = [&](int bit, float x0, float y0, float x1, float y1) {
      if (draw && (s >> bit & 1) != 0) g.target->FillRectangle({x + x0, top + y0, x + x1, top + y1}, brush);
    };
    bar(0, t + gap, 0.f, w - t - gap, t);
    bar(1, w - t, t + gap, w, mid - gap);
    bar(2, w - t, mid + gap, w, height - t - gap);
    bar(3, t + gap, height - t, w - t - gap, height);
    bar(4, 0.f, mid + gap, t, height - t - gap);
    bar(5, 0.f, t + gap, t, mid - gap);
    bar(6, t + gap, mid - t * 0.5f, w - t - gap, mid + t * 0.5f);
    x += w + t * 1.3f;
  }
  return x - start;
}

std::wstring Wide(const char* text) {
  wchar_t wide[256] = L"";
  MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, 255);
  return wide;
}

std::wstring Upper(std::wstring text) {
  if (!text.empty()) CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
  return text;
}

template <typename... T>
std::wstring Format(const wchar_t* format, T... values) {
  wchar_t text[128];
  _snwprintf_s(text, _TRUNCATE, format, values...);
  return text;
}

// ---- What is shown ----

struct View {
  bool game = false;   // a game with HSF runs
  bool quiet = false;  // it runs but has shown no new frame for a while
  link::Stats stats;
} g_view;
uint64_t g_asked = 0;  // the newest Stats::monitor_asked of all games: 0 = no game wants the monitor
uint32_t g_shown_pid = 0;
hsf::pc::Snapshot g_pc;

// The game in front of the player, else the one shown before, else the first. Reads the window in front's process number only.
void ReadGames() {
  DWORD front = 0;
  if (const HWND window = GetForegroundWindow()) GetWindowThreadProcessId(window, &front);
  link::Stats stats, best;
  int best_rank = 0;
  g_asked = 0;
  for (int i = 0; i < link::MAX_GAMES; ++i) {
    if (!link::Read(i, &stats)) continue;
    g_asked = std::max(g_asked, stats.monitor_asked);
    const int rank = stats.pid == front ? 3 : stats.pid == g_shown_pid ? 2 : 1;
    if (rank <= best_rank) continue;
    best_rank = rank;
    best = stats;
  }
  g_view.game = best_rank != 0;
  g_shown_pid = g_view.game ? best.pid : 0;
  hsf::pc::SetGame(g_shown_pid);
  if (!g_view.game) return;
  g_view.stats = best;
  const uint64_t now = GetTickCount64();
  g_view.quiet = now > best.tick && now - best.tick > QUIET_MS;
  // The player's own colours and numbers, as HSF has them in this game. They stay when the game closes.
  if (best.controls == 0) return;
  g_look.SetColours(best.panel_rgb, best.accent_rgb);
  g_look.hud = best.hud_numbers != 0;
}

// The game's frame times over the same minute as the PC's readings. HSF sends only its newest frames, so what is new in them is kept here.
struct Minute {
  struct Part {  // the frames of one reading's time
    float sum = 0.f, worst = 0.f;
    int count = 0, hitches = 0;
  };
  uint32_t pid = 0;
  std::vector<float> seen;   // HSF's newest frames at the last look
  Part open;
  std::vector<Part> parts;   // oldest first, HISTORY of them
} g_minute;

// Takes the frames that came since the last look.
void TakeFrames() {
  const link::Stats& s = g_view.stats;
  const uint32_t pid = g_view.game ? s.pid : 0;
  if (pid != g_minute.pid) {
    g_minute = {};
    g_minute.pid = pid;
  }
  if (!g_view.game || s.frame_count < 2) return;
  const std::vector<float> now(s.frames, s.frames + std::min(s.frame_count, link::FRAMES));
  const std::vector<float> seen = std::exchange(g_minute.seen, now);
  if (seen.empty()) return;
  // The end of the last look is the start of this one; what follows it is new.
  size_t fresh = 0;
  for (; fresh < now.size(); ++fresh) {
    const size_t both = now.size() - fresh;
    if (both <= seen.size() && std::equal(now.begin(), now.begin() + both, seen.end() - both)) break;
  }
  std::vector<float> sorted = now;
  std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
  const float median = sorted[sorted.size() / 2];
  for (size_t i = now.size() - fresh; i < now.size(); ++i) {
    g_minute.open.sum += now[i];
    g_minute.open.worst = std::max(g_minute.open.worst, now[i]);
    ++g_minute.open.count;
    if (now[i] > median * 2.f) ++g_minute.open.hitches;
  }
}

// With every reading of the PC's numbers, so both lines move together.
void CloseMinutePart() {
  if (g_minute.parts.size() >= hsf::pc::HISTORY) g_minute.parts.erase(g_minute.parts.begin());
  g_minute.parts.push_back(std::exchange(g_minute.open, {}));
}

// Whether there is something to click on.
bool Controls() { return g_view.game && g_view.stats.controls != 0; }

// ---- The window's contents ----

// What the mouse can do, and where: filled while drawing, so a click always means what is on screen.
enum class Act { none, pin, close, full, more, set, cap };
struct Hot {
  D2D1_RECT_F at{};
  Act act = Act::none;
  link::Set what = link::Set::enabled;
  int value = 0;
  bool Same(const Hot& o) const { return act == o.act && what == o.what && value == o.value; }
};
std::vector<Hot> g_hot;
Hot g_hover, g_pressed;
bool g_pinned = true;
bool g_full = false;        // over a whole monitor
bool g_more = false;        // the narrow window's MORE CONTROLS is open
float g_reveal = 0.f;       // the hidden controls: 0 away, 1 up
bool g_mouse_awake = false;  // the mouse moved over the window a moment ago
int g_cap_drag = -1;        // the FPS cap under the mouse while its bar is dragged

// Four arrangements, picked by the window's shape and size: one column, two by two, four across, and the timeline for a big wide window and full
// screen. Each is laid out in units of its own and scaled to the window; room that is left over goes to the graphs.
enum class Shape { narrow, square, wide, timeline };
struct Layout {
  Shape shape = Shape::narrow;
  float w = 400.f, h = 470.f, scale = 1.f;
  float strip_top = 0.f, strip_end = 0.f;  // the game's numbers, which change faster than the rest
} g_at;

constexpr float ROW = 23.f;        // one row of controls
constexpr float HEAD = 38.f, FOOT = 34.f;
constexpr int MORE_ROWS = 8;       // rows behind MORE CONTROLS

bool Across(Shape shape) { return shape == Shape::wide || shape == Shape::timeline; }
bool ControlsInside(Shape shape) { return !g_full && !Across(shape); }

D2D1_SIZE_F LeastSize(Shape shape) {
  if (shape == Shape::timeline) return {960.f, 510.f};
  if (shape == Shape::wide) return {640.f, 360.f};
  if (shape == Shape::square) return {680.f, HEAD + 66.f + 232.f + 12.f + (ControlsInside(shape) ? ROW * 5.f + 12.f : 0.f) + FOOT};
  return {400.f, HEAD + 112.f + 212.f + 8.f + (ControlsInside(shape) ? ROW * 2.f + 12.f + (g_more ? ROW * MORE_ROWS : 0.f) : 0.f) + FOOT};
}

Layout LayoutFor(int width, int height) {
  Layout l;
  const float shape = static_cast<float>(width) / static_cast<float>(std::max(height, 1));
  // The timeline's text is small: a window under its own size in pixels gets four across.
  const bool big = g_full || (width >= 960 && height >= 510);
  l.shape = shape >= 1.5f ? (big ? Shape::timeline : Shape::wide) : shape >= 1.05f ? Shape::square : Shape::narrow;
  const D2D1_SIZE_F least = LeastSize(l.shape);
  l.scale = std::min(static_cast<float>(width) / least.width, static_cast<float>(height) / least.height);
  l.w = static_cast<float>(width) / l.scale;
  l.h = static_cast<float>(height) / l.scale;
  return l;
}

float Right() { return g_at.w - PAD; }
bool Inside(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
bool Hovered(Act act, link::Set what = link::Set::enabled, int value = 0) {
  Hot hot;
  hot.act = act;
  hot.what = what;
  hot.value = value;
  return g_hover.Same(hot);
}
void AddHot(const D2D1_RECT_F& at, Act act, link::Set what = link::Set::enabled, int value = 0) { g_hot.push_back({at, act, what, value}); }

// Two small lines beside a big number, the lower one on the number's baseline. Returns the wider one's width.
float TwoLines(float x, float y, const std::wstring& upper, const std::wstring& lower, float size = 12.f, bool draw = true) {
  return std::max(Text(upper, x, y - size * 1.17f, size, DIM, false, At::left, 0.f, draw), Text(lower, x, y, size, DIM, false, At::left, 0.f, draw));
}

struct GameNumbers {
  std::wstring out, out_ms, base, base_ms, low;
  uint32_t out_colour = DIM, colour = DIM;
};

GameNumbers ReadNumbers() {
  const link::Stats& s = g_view.stats;
  GameNumbers n;
  const bool on = s.generating != 0;
  n.out = on ? Format(L"%.0f", s.out_fps) : L"OFF";
  n.out_ms = on && s.out_fps > 0.f ? Format(L"%.1f MS", 1000.f / s.out_fps) : L"-- MS";
  n.base = Format(L"%.0f", s.base_fps);
  n.base_ms = s.base_fps > 0.f ? Format(L"%.1f MS", 1000.f / s.base_fps) : L"-- MS";
  n.low = s.low_fps > 0.f ? Format(L"%.0f", s.low_fps) : L"";
  n.colour = g_view.quiet ? DIM : TEXT;
  n.out_colour = g_view.quiet ? DIM : on ? TEXT : s.note_kind == link::Note::problem ? RED : DIM;
  return n;
}

// A number and its two small lines. Returns the room both take, the same for any number of as many digits, so nothing beside them shakes.
float NumberWithLines(float x, float y, float height, const std::wstring& number, uint32_t rgb, const std::wstring& upper, const std::wstring& lower, float size,
                      bool draw = true) {
  const float digits = Number(number, x, y, height, rgb, draw), least = Number(number.size() < 3 ? L"00" : L"000", 0.f, 0.f, height, 0, false);
  const float gap = height * 0.1f + 4.f;
  return std::max(digits, least) + gap + std::max(TwoLines(x + digits + gap, y, upper, lower, size, draw), TextWidth(L"00.0 MS", size));
}

// The reason nothing is generated, or the problem: in the frame graph's place, wrapped to the room there.
void DrawNote(const D2D1_RECT_F& at) {
  const link::Stats& s = g_view.stats;
  const std::wstring all = Upper(Wide(s.note));
  const float width = at.right - at.left, height = at.bottom - at.top;
  std::vector<std::wstring> lines;
  float size = 14.f;
  for (;; size -= 1.f) {
    lines.assign(1, L"");
    for (size_t from = 0; from < all.size();) {
      size_t stop = all.find(L' ', from);
      if (stop == std::wstring::npos) stop = all.size();
      const std::wstring word = all.substr(from, stop - from), tried = lines.back().empty() ? word : lines.back() + L" " + word;
      if (!lines.back().empty() && TextWidth(tried, size) > width) lines.push_back(word);
      else lines.back() = tried;
      from = stop + 1;
    }
    if (size * 1.25f * static_cast<float>(lines.size()) <= height || size <= 8.f) break;
  }
  const float line = size * 1.25f;
  float y = at.top + (height - line * static_cast<float>(lines.size())) * 0.5f + size * 0.95f;
  for (const std::wstring& text : lines) {
    Text(text, at.left, y, size, s.note_kind == link::Note::problem ? RED : AMBER, false, At::left, width);
    y += line;
  }
}

// The game's frame times as a thin line, newest at the right, red into and out of a hitch (a frame over twice the median), as on HSF's overlays.
void DrawFrames(const D2D1_RECT_F& at) {
  const link::Stats& s = g_view.stats;
  const float width = at.right - at.left, height = at.bottom - at.top;
  if (s.frame_count < 2) return;
  std::vector<float> sorted(s.frames, s.frames + s.frame_count);
  std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
  const float median = std::max(sorted[sorted.size() / 2], 0.01f), most = median * 2.5f, step = width / static_cast<float>(link::FRAMES - 1);
  const float x0 = at.right - step * static_cast<float>(s.frame_count - 1);
  const auto y_of = [&](float ms) { return at.bottom - std::clamp(ms / most, 0.f, 1.f) * height; };
  for (uint32_t i = 1; i < s.frame_count; ++i) {
    const bool hitch = s.frames[i] > median * 2.f || s.frames[i - 1] > median * 2.f;
    Line(x0 + step * static_cast<float>(i - 1), y_of(s.frames[i - 1]), x0 + step * static_cast<float>(i), y_of(s.frames[i]), hitch ? RED : g_view.quiet ? DIM : TEXT,
         1.2f);
  }
}

void DrawFramesOrNote(const D2D1_RECT_F& at) {
  if (g_view.stats.note_kind != link::Note::none && g_view.stats.note[0] != '\0') DrawNote(at);
  else DrawFrames(at);
}

void DrawNoSignal(const D2D1_RECT_F& at) {
  const float x = (at.left + at.right) * 0.5f, y = (at.top + at.bottom) * 0.5f;
  const std::wstring words = L"NO SIGNAL";
  Box(words, x - Box(words, 0.f, 0.f, 15.f, 0, false) * 0.5f, y - 1.f, 15.f, g_look.accent);
  Text(L"START A GAME WITH HSF", x, y + 22.f, 12.f, DIM, false, At::centre);
}

void DrawTimelineGame();

// The game's part, between strip_top and strip_end.
void DrawGame() {
  const float top = g_at.strip_top, end = g_at.strip_end, high = end - top;
  if (g_at.shape == Shape::timeline) return DrawTimelineGame();
  if (!g_view.game) return DrawNoSignal({PAD, top, Right(), end});
  const GameNumbers n = ReadNumbers();
  if (g_at.shape == Shape::wide) {
    // The frames shown fill the height, the other two stand one over the other beside them.
    const float big = high * 0.60f, lesser = high * 0.25f, size = std::clamp(high * 0.125f, 12.f, 20.f);
    const float base = top + high * 0.5f + big * 0.5f;
    float x = PAD + NumberWithLines(PAD, base, big, n.out, n.out_colour, L"FG FPS", n.out_ms, size) + 22.f;
    const float upper = base - big + lesser;
    float width = NumberWithLines(x, upper, lesser, n.base, n.colour, L"BASE", n.base_ms, size * 0.9f);
    if (!n.low.empty()) width = std::max(width, NumberWithLines(x, base, lesser, n.low, n.colour, L"1%", L"LOW", size * 0.9f));
    x += width + 22.f;
    DrawFramesOrNote({x, top + high * 0.1f, Right(), end - high * 0.1f});
    return;
  }
  if (g_at.shape == Shape::square) {
    const float y = top + high * 0.5f + 17.f;
    float x = PAD + NumberWithLines(PAD, y, 34.f, n.out, n.out_colour, L"FG FPS", n.out_ms, 12.f) + 16.f;
    x += NumberWithLines(x, y, 20.f, n.base, n.colour, L"BASE", n.base_ms, 12.f) + 14.f;
    if (!n.low.empty()) x += NumberWithLines(x, y, 20.f, n.low, n.colour, L"1%", L"LOW", 12.f);
    DrawFramesOrNote({x, top + 8.f, Right(), end - 8.f});
    return;
  }
  const float y = top + 46.f;
  NumberWithLines(PAD, y, 36.f, n.out, n.out_colour, L"FG FPS", n.out_ms, 12.f);
  const float base_width = NumberWithLines(0.f, 0.f, 22.f, n.base, 0, L"BASE", n.base_ms, 12.f, false);
  const float low_width = Number(n.low, 0.f, 0.f, 22.f, 0, false) + 6.f + TextWidth(L"LOW", 12.f);
  const float low_x = Right() - low_width;
  if (!n.low.empty()) {
    const float digits = Number(n.low, low_x, y, 22.f, n.colour);
    TwoLines(low_x + digits + 6.f, y, L"1%", L"LOW");
  }
  NumberWithLines(low_x - 10.f - base_width, y, 22.f, n.base, n.colour, L"BASE", n.base_ms, 12.f);
  DrawFramesOrNote({PAD, top + 58.f, Right(), end - 6.f});
}

// ---- The PC's panels ----

struct Panel {
  const wchar_t* name;
  std::wstring model;
  uint32_t rgb;
  float load;
  const std::vector<float>* line;
  std::vector<std::pair<std::wstring, uint32_t>> readings;
};

std::vector<Panel> ReadPanels() {
  const hsf::pc::Reading& r = g_pc.now;
  constexpr float NONE = hsf::pc::NONE;
  const auto percent = [](float used, float total) { return used >= 0.f && total > 0.f ? used / total * 100.f : hsf::pc::NONE; };
  std::vector<Panel> all{{L"GPU", Upper(r.gpu_name), 0x8FD17A, r.gpu_load, &g_pc.gpu, {}},
                         {L"CPU", Upper(r.cpu_name), 0xF0A04A, r.cpu_load, &g_pc.cpu, {}},
                         {L"VRAM", L"", 0x5FC9C0, percent(r.vram_used, r.vram_total), &g_pc.vram, {}},
                         {L"RAM", L"", 0x85B7F5, percent(r.ram_used, r.ram_total), &g_pc.ram, {}}};
  // A reading this PC does not have is left out.
  const auto add = [&](int panel, float value, const wchar_t* format, float hot = 1e9f) {
    if (value != NONE) all[panel].readings.push_back({Format(format, value), value >= hot ? RED : TEXT});
  };
  add(0, r.gpu_temp, L"%.0f \x00B0""C", 87.f);
  add(0, r.gpu_mhz, L"%.0f MHZ");
  add(0, r.gpu_watts, L"%.0f W");
  add(0, r.gpu_fan, L"FAN %.0f%%");
  add(1, r.cpu_temp, L"%.0f \x00B0""C", 95.f);
  add(1, r.cpu_mhz, L"%.0f MHZ");
  add(1, r.cpu_watts, L"%.0f W");
  add(1, r.cpu_top, L"TOP CORE %.0f%%");
  if (r.vram_used != NONE) all[2].readings.push_back({Format(L"%.1f / %.0f GB", r.vram_used, r.vram_total), TEXT});
  add(2, r.vram_game, L"GAME %.1f GB");
  if (r.ram_used != NONE) all[3].readings.push_back({Format(L"%.1f / %.0f GB", r.ram_used, r.ram_total), TEXT});
  add(3, r.ram_game, L"GAME %.1f GB");
  return all;
}

// The last minute of one load, filled under its line. `most` is the value at the top; where there is no reading the line has a gap.
void DrawLoad(const std::vector<float>& line, const D2D1_RECT_F& at, uint32_t rgb, float most = 100.f, float fill = 0.16f) {
  Line(at.left, at.bottom, at.right, at.bottom, g_look.line);
  const float step = (at.right - at.left) / static_cast<float>(hsf::pc::HISTORY - 1), height = at.bottom - at.top;
  const float x0 = at.right - step * static_cast<float>(line.size()) + step;
  const auto point = [&](size_t i) { return D2D1_POINT_2F{x0 + step * static_cast<float>(i), at.bottom - std::clamp(line[i] / most, 0.f, 1.f) * height}; };
  const auto shape = [&](size_t from, size_t to, bool closed) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(g.d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return ComPtr<ID2D1PathGeometry>();
    sink->BeginFigure(closed ? D2D1_POINT_2F{point(from).x, at.bottom} : point(from), closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t i = closed ? from : from + 1; i < to; ++i) sink->AddLine(point(i));
    if (closed) sink->AddLine({point(to - 1).x, at.bottom});
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    sink->Close();
    return path;
  };
  for (size_t from = 0; from < line.size();) {
    size_t to = from;
    while (to < line.size() && line[to] >= 0.f) ++to;
    if (to - from >= 2) {
      if (const auto under = shape(from, to, true)) g.target->FillGeometry(under.Get(), Colour(rgb, fill));
      if (const auto over = shape(from, to, false)) g.target->DrawGeometry(over.Get(), Colour(rgb), 1.2f);
    }
    from = to + 1;
  }
}

void DrawPanel(const Panel& p, const D2D1_RECT_F& at) {
  const std::wstring load = p.load >= 0.f ? Format(L"%.0f", p.load) : L"--";
  const float width = at.right - at.left;
  if (g_at.shape == Shape::narrow) {
    // Name and load beside the graph, the readings under both.
    const float graph = at.left + 100.f, low = at.bottom - 19.f, mid = (at.top + low) * 0.5f + 6.f;
    Text(p.name, at.left, mid, 15.f, p.rgb, true);
    const float sign = Text(L"%", graph - 10.f, mid, 12.f, p.rgb, false, At::right);
    Number(load, graph - 13.f - sign - Number(load, 0.f, 0.f, 14.f, 0, false), mid, 14.f, p.rgb);
    DrawLoad(*p.line, {graph, at.top + 2.f, at.right, low}, p.rgb);
    float x = at.left;
    for (const auto& [text, rgb] : p.readings) x += Text(text, x, at.bottom - 4.f, 12.5f, rgb) + 13.f;
    return;
  }
  const bool wide = g_at.shape == Shape::wide;
  const float high = at.bottom - at.top;
  const float digits = wide ? std::clamp(high * 0.15f, 20.f, 40.f) : 20.f, head = at.top + digits, size = wide ? 12.f : 13.f;
  const float name = Text(p.name, at.left, head, 17.f, p.rgb, true);
  const float sign = Text(L"%", at.right, head, 13.f, p.rgb, false, At::right);
  const float number = Number(load, 0.f, 0.f, digits, 0, false);
  Number(load, at.right - sign - 3.f - number, head, digits, p.rgb);
  const float room = width - name - 8.f - number - sign - 12.f;
  // The model's name only when all of it fits.
  if (!p.model.empty() && TextWidth(p.model, 11.5f) <= room) Text(p.model, at.left + name + 8.f, head, 11.5f, DIM);
  const float line = size * 1.35f;
  const float lines = wide ? 2.f : 1.f, low = at.bottom - line * lines - 3.f;
  DrawLoad(*p.line, {at.left, head + 8.f, at.right, low}, p.rgb);
  float x = at.left;
  for (size_t i = 0; i < p.readings.size(); ++i) {
    const auto& [text, rgb] = p.readings[i];
    if (wide) {
      // Two by two.
      Text(text, i % 2 == 0 ? at.left : at.left + width * 0.5f, low + line * static_cast<float>(1 + i / 2), size, rgb);
    } else {
      x += Text(text, x, low + line, size, rgb) + 15.f;
    }
  }
}

void DrawTimeline(const D2D1_RECT_F& at);

void DrawPanels(const D2D1_RECT_F& at) {
  if (g_at.shape == Shape::timeline) return DrawTimeline(at);
  const std::vector<Panel> panels = ReadPanels();
  const int across = g_at.shape == Shape::wide ? 4 : g_at.shape == Shape::square ? 2 : 1, down = 4 / across;
  const float gap_x = across == 4 ? 20.f : 26.f, gap_y = down == 4 ? 8.f : 14.f;
  const float w = (at.right - at.left - gap_x * static_cast<float>(across - 1)) / static_cast<float>(across);
  const float h = (at.bottom - at.top - gap_y * static_cast<float>(down - 1)) / static_cast<float>(down);
  for (int i = 0; i < 4; ++i) {
    const float x = at.left + (w + gap_x) * static_cast<float>(i % across), y = at.top + (h + gap_y) * static_cast<float>(i / across);
    DrawPanel(panels[i], {x, y, x + w, y + h});
  }
}

// ---- The timeline ----

void Outline(const D2D1_RECT_F& at, uint32_t rgb) { g.target->DrawRectangle({at.left + 0.5f, at.top + 0.5f, at.right - 0.5f, at.bottom - 0.5f}, Colour(rgb), 1.f); }

// The game's numbers in one outlined row: the frames shown, then a cell for each of the others.
void DrawTimelineGame() {
  const D2D1_RECT_F at{PAD, g_at.strip_top, Right(), g_at.strip_end - 1.f};
  g.target->FillRectangle(at, Colour(g_look.lane));
  Outline(at, g_look.border);
  if (!g_view.game) return DrawNoSignal(at);
  const link::Stats& s = g_view.stats;
  const GameNumbers n = ReadNumbers();
  const float base = at.bottom - 14.f, big = 76.f;
  const float digits = Number(n.out, at.left + 14.f, base, big, n.out_colour), room = std::max(digits, Number(L"000", 0.f, 0.f, big, 0, false));
  const float beside = at.left + 14.f + digits + 12.f;
  Text(L"FG FPS", beside, base - 25.f, 14.f, DIM);
  Text(n.out_ms, beside, base, 20.f, n.out_colour, true);
  const float from = at.left + 14.f + room + 12.f + TextWidth(L"00.0 MS", 20.f, true) + 18.f;

  struct Cell {
    const wchar_t* name;
    std::wstring value, unit;
    float height;
    uint32_t rgb;
  };
  std::vector<Cell> cells{{L"BASE", n.base, L"", 38.f, n.colour}};
  if (!n.low.empty()) cells.push_back({L"1% LOW", n.low, L"", 38.f, n.colour});
  const size_t kept = cells.size();
  cells.push_back({L"FPS CAP", s.fps_cap != 0 ? Format(L"%u", s.fps_cap) : L"OFF", L"", 26.f, s.fps_cap != 0 ? n.colour : DIM});
  if (g_pc.now.gpu_watts != hsf::pc::NONE) cells.push_back({L"GPU POWER", Format(L"%.0f", g_pc.now.gpu_watts), L"W", 26.f, TEXT});
  if (g_pc.now.cpu_watts != hsf::pc::NONE) cells.push_back({L"CPU POWER", Format(L"%.0f", g_pc.now.cpu_watts), L"W", 26.f, TEXT});
  const float width = (at.right - from) / static_cast<float>(cells.size());
  // Why nothing is generated, or the problem, takes the place of all but the game's own numbers.
  const bool note = s.note_kind != link::Note::none && s.note[0] != '\0';
  for (size_t i = 0; i < (note ? kept : cells.size()); ++i) {
    const Cell& cell = cells[i];
    const float left = from + width * static_cast<float>(i);
    Line(left, at.top, left, at.bottom, g_look.border);
    Text(cell.name, left + 14.f, at.top + 23.f, 13.f, DIM);
    const float number = Number(cell.value, left + 14.f, base, cell.height, cell.rgb);
    Text(cell.unit, left + 14.f + number + 5.f, base, 16.f, DIM);
  }
  if (!note) return;
  const float left = from + width * static_cast<float>(kept);
  Line(left, at.top, left, at.bottom, g_look.border);
  DrawNote({left + 14.f, at.top + 10.f, at.right - 14.f, at.bottom - 10.f});
}

struct Lane {
  const wchar_t* name;
  std::wstring value;
  const wchar_t* unit;
  std::vector<float> line;
  float most = 100.f;
  struct Detail {
    const wchar_t* name;
    std::wstring value;
    uint32_t rgb = TEXT;
  };
  std::vector<Detail> details;
};

std::vector<Lane> ReadLanes() {
  const hsf::pc::Reading& r = g_pc.now;
  constexpr float NONE = hsf::pc::NONE;
  const auto percent = [](float used, float total) { return used >= 0.f && total > 0.f ? Format(L"%.0f", used / total * 100.f) : std::wstring(L"--"); };
  const auto load = [](float value) { return value >= 0.f ? Format(L"%.0f", value) : std::wstring(L"--"); };
  Lane frames{L"FRAME TIME", L"--", L"MS"};
  float sum = 0.f, worst = 0.f;
  int count = 0, hitches = 0;
  for (const Minute::Part& part : g_minute.parts) {
    frames.line.push_back(part.count > 0 ? part.worst : NONE);
    sum += part.sum;
    count += part.count;
    hitches += part.hitches;
    worst = std::max(worst, part.worst);
  }
  if (count > 0) {
    const float average = sum / static_cast<float>(count);
    if (const Minute::Part& last = g_minute.parts.back(); last.count > 0) frames.value = Format(L"%.1f", last.sum / static_cast<float>(last.count));
    frames.details = {{L"AVERAGE", Format(L"%.1f MS", average)}, {L"WORST", Format(L"%.1f MS", worst), hitches > 0 ? RED : TEXT}, {L"HITCHES", Format(L"%d", hitches), hitches > 0 ? RED : TEXT}};
    // One long hitch must not flatten the rest of the minute.
    const float need = std::max(average * 2.f, std::min(worst, average * 4.f));
    for (const float most : {4.f, 10.f, 20.f, 30.f, 40.f, 50.f, 100.f, 200.f, 500.f, 1000.f}) {
      frames.most = most;
      if (most >= need) break;
    }
  }
  std::vector<Lane> all{std::move(frames),
                        {L"GPU", load(r.gpu_load), L"%", g_pc.gpu},
                        {L"CPU", load(r.cpu_load), L"%", g_pc.cpu},
                        {L"VRAM", percent(r.vram_used, r.vram_total), L"%", g_pc.vram},
                        {L"RAM", percent(r.ram_used, r.ram_total), L"%", g_pc.ram}};
  // A reading this PC does not have is left out.
  const auto add = [&](int lane, const wchar_t* name, float value, const wchar_t* format, float hot = 1e9f) {
    if (value != NONE) all[lane].details.push_back({name, Format(format, value), value >= hot ? RED : TEXT});
  };
  add(1, L"TEMP", r.gpu_temp, L"%.0f \x00B0""C", 87.f);
  add(1, L"CLOCK", r.gpu_mhz, L"%.0f MHZ");
  add(1, L"FAN", r.gpu_fan, L"%.0f %%");
  add(2, L"TEMP", r.cpu_temp, L"%.0f \x00B0""C", 95.f);
  add(2, L"CLOCK", r.cpu_mhz, L"%.0f MHZ");
  add(2, L"TOP CORE", r.cpu_top, L"%.0f %%");
  add(3, L"USED", r.vram_used, L"%.1f GB");
  add(3, L"GAME", r.vram_game, L"%.1f GB");
  add(3, L"TOTAL", r.vram_total, L"%.0f GB");
  add(4, L"USED", r.ram_used, L"%.1f GB");
  add(4, L"GAME", r.ram_game, L"%.1f GB");
  add(4, L"TOTAL", r.ram_total, L"%.0f GB");
  return all;
}

// Five lanes over one minute, the same moment at the same place in each, with the worst hitches marked through all of them.
void DrawTimeline(const D2D1_RECT_F& at) {
  constexpr float GAP = 4.f, DETAIL = 70.f;
  const std::vector<Lane> lanes = ReadLanes();
  const float count = static_cast<float>(lanes.size()), axis = at.bottom - 15.f, high = (axis - at.top - GAP * (count - 1.f)) / count;
  const float left = at.left + 142.f, right = at.right - DETAIL * 3.f - 12.f;
  for (size_t i = 0; i < lanes.size(); ++i) {
    const Lane& lane = lanes[i];
    const float top = at.top + (high + GAP) * static_cast<float>(i), end = top + high;
    const bool first = i == 0;
    g.target->FillRectangle({at.left, top, at.right, end}, Colour(g_look.lane));
    const D2D1_RECT_F graph{left, top + 7.f, right, end - 7.f};
    const float middle = (graph.top + graph.bottom) * 0.5f;
    for (const float y : {graph.top, middle}) g.target->DrawLine({left, y}, {right, y}, Colour(g_look.line), 1.f, g.dots.Get());
    Text(Format(L"%.0f", lane.most), left - 6.f, graph.top + 5.f, 10.f, DIM, false, At::right);
    Text(Format(L"%.0f", lane.most * 0.5f), left - 6.f, middle + 3.5f, 10.f, DIM, false, At::right);
    DrawLoad(lane.line, graph, first ? g_look.accent : TEXT, lane.most, first ? 0.16f : 0.09f);
    Outline({at.left, top, at.right, end}, g_look.border);
    if (first) g.target->FillRectangle({at.left, top, at.left + 3.f, end}, Colour(g_look.accent));
    Text(lane.name, at.left + 14.f, top + high * 0.5f - 10.f, 14.f, DIM, true);
    const float base = top + high * 0.5f + 20.f, number = Number(lane.value, at.left + 14.f, base, 23.f, TEXT);
    Text(lane.unit, at.left + 14.f + number + 5.f, base, 14.f, DIM);
    for (size_t k = 0; k < lane.details.size(); ++k) {
      const float x = right + 16.f + DETAIL * static_cast<float>(k);
      Text(lane.details[k].name, x, top + high * 0.5f - 5.f, 11.5f, DIM);
      Text(lane.details[k].value, x, top + high * 0.5f + 14.f, 16.f, lane.details[k].rgb, true);
    }
  }
  static const wchar_t* const AGO[] = {L"60 S", L"45", L"30", L"15", L"NOW"};
  for (int i = 0; i < 5; ++i) Text(AGO[i], left + (right - left) * 0.25f * static_cast<float>(i), at.bottom - 2.f, 11.f, DIM, false, i == 0 ? At::left : i == 4 ? At::right : At::centre);

  std::vector<size_t> hitches;
  for (size_t i = 0; i < g_minute.parts.size(); ++i)
    if (g_minute.parts[i].hitches > 0) hitches.push_back(i);
  std::sort(hitches.begin(), hitches.end(), [](size_t a, size_t b) { return g_minute.parts[a].worst > g_minute.parts[b].worst; });
  if (hitches.size() > 3) hitches.resize(3);
  for (size_t i = hitches.size(); i-- > 0;) {
    const float x = right - (right - left) / static_cast<float>(hsf::pc::HISTORY - 1) * static_cast<float>(g_minute.parts.size() - 1 - hitches[i]);
    g.target->DrawLine({x, at.top}, {x, axis}, Colour(RED, i == 0 ? 1.f : 0.5f), 1.f, g.dots.Get());
    if (i != 0) continue;
    const std::wstring words = Format(L"HITCH %.0f MS", g_minute.parts[hitches[0]].worst);
    const float width = TextWidth(words, 12.f, true) + 10.f, from = x + width + 4.f > right ? x - width - 4.f : x + 4.f;
    g.target->FillRectangle({from, at.top + 4.f, from + width, at.top + 20.f}, Colour(g_look.panel));
    Text(words, from + 5.f, at.top + 16.f, 12.f, RED, true);
  }
}

// ---- The controls ----

constexpr float LABEL = 76.f, SMALL = 12.5f;

// One small outlined box with a word in it; returns its width. Not clickable while `off`.
float WordBox(const std::wstring& text, float x, float y, bool lit, bool off, Act act, link::Set what, int value) {
  const float width = TextWidth(text, SMALL) + 12.f;
  const D2D1_RECT_F at{x, y + 2.f, x + width, y + ROW - 3.f};
  const bool over = !off && Hovered(act, what, value);
  const uint32_t rgb = off ? g_look.border : lit ? g_look.accent : over ? TEXT : DIM;
  g.target->DrawRectangle({at.left + 0.5f, at.top + 0.5f, at.right - 0.5f, at.bottom - 0.5f}, Colour(off ? g_look.line : lit ? g_look.accent : over ? DIM : g_look.border), 1.f);
  Text(text, x + 6.f, y + ROW * 0.5f + SMALL * 0.36f, SMALL, rgb);
  if (!off) AddHot(at, act, what, value);
  return width;
}

void Choices(float x, float y, std::initializer_list<const wchar_t*> names, int first, int picked, uint32_t off, link::Set what) {
  int i = 0;
  for (const wchar_t* const name : names) {
    x += WordBox(name, x, y, i + first == picked, (off >> i & 1u) != 0, Act::set, what, i + first) + 4.f;
    ++i;
  }
}

// The FPS cap's bar, remembered so a drag knows what each place on it means.
D2D1_RECT_F g_cap_bar{};

int CapAt(float x) {
  const link::Stats& s = g_view.stats;
  const float part = std::clamp((x - g_cap_bar.left) / std::max(g_cap_bar.right - g_cap_bar.left, 1.f), 0.f, 1.f);
  return static_cast<int>(std::lround(static_cast<float>(s.cap_min) + part * static_cast<float>(s.cap_max - s.cap_min)));
}

// Row `row` of the controls; `width` is the column's.
void DrawControl(int row, float x, float y, float width) {
  using link::Set;
  const link::Stats& s = g_view.stats;
  static const wchar_t* const NAMES[] = {L"MULTIPLIER", L"FRAME GEN", L"ENGINE", L"MOTION", L"REFLEX", L"FPS CAP", L"OVERLAY", L"NUMBERS", L"COLOURS"};
  const float base = y + ROW * 0.5f + SMALL * 0.36f;
  Text(NAMES[row], x, base, 12.f, DIM);
  const float left = x + LABEL;
  switch (row) {
    case 0:
      if (s.multiplier_elsewhere != 0) Text(L"SET IN MFG-UNLOCKER (BACKSPACE)", left, base, SMALL, AMBER, false, At::left, width - LABEL);
      else Choices(left, y, {L"2X", L"3X", L"4X", L"5X", L"6X"}, 2, static_cast<int>(s.multiplier_pick), s.multiplier_off, Set::multiplier);
      break;
    case 1:
      WordBox(L"ON", left, y, s.enabled != 0, false, Act::set, Set::enabled, 1);
      WordBox(L"OFF", left + TextWidth(L"ON", SMALL) + 16.f, y, s.enabled == 0, false, Act::set, Set::enabled, 0);
      break;
    case 2:
      Choices(left, y, {L"DLSS-G", L"XEMFG"}, 0, static_cast<int>(s.engine_pick), 0, Set::engine);
      {
        const float at = left + TextWidth(L"DLSS-G", SMALL) + TextWidth(L"XEMFG", SMALL) + 34.f;
        if (s.engine_pick != s.engine_running) Text(L"RESTART THE GAME", at, base, 12.f, AMBER, false, At::left, x + width - at);
        else if (s.engine_pick == 0) Text(L"< RECOMMENDED", at, base, 12.f, DIM, false, At::left, x + width - at);
      }
      break;
    case 3:
      Choices(left, y, {L"AUTO", s.motion_luma != 0 ? L"LUMA" : L"DLSS", L"FLOW"}, 0, static_cast<int>(s.motion_pick), s.motion_off, Set::motion);
      break;
    case 4:
      Choices(left, y, {L"OFF", L"ON", L"ON+BOOST"}, 0, static_cast<int>(s.reflex_pick), s.reflex_off, Set::reflex);
      break;
    case 5: {
      const int cap = g_cap_drag >= 0 ? g_cap_drag : static_cast<int>(s.fps_cap);
      const std::wstring hz = s.monitor_hz != 0 ? Format(L"%u HZ", s.monitor_hz) : L"";
      const float buttons = TextWidth(L"OFF", SMALL) + 12.f + (hz.empty() ? 0.f : TextWidth(hz, SMALL) + 16.f);
      const float end = std::min(x + width, left + 290.f) - buttons, middle = y + ROW * 0.5f;
      g_cap_bar = {left + 5.f, y, end - 42.f, y + ROW};
      const float part = s.cap_max > s.cap_min ? std::clamp((static_cast<float>(cap) - static_cast<float>(s.cap_min)) / static_cast<float>(s.cap_max - s.cap_min), 0.f, 1.f) : 0.f;
      const float thumb = g_cap_bar.left + part * (g_cap_bar.right - g_cap_bar.left);
      Line(g_cap_bar.left, middle, g_cap_bar.right, middle, g_look.border, 2.f);
      if (cap > 0) Line(g_cap_bar.left, middle, thumb, middle, g_look.accent, 2.f);
      const bool lively = g_cap_drag >= 0 || Hovered(Act::cap);
      g.target->FillRectangle({thumb - 2.5f, middle - 6.f, thumb + 2.5f, middle + 6.f}, Colour(cap > 0 ? g_look.accent : lively ? TEXT : DIM));
      AddHot({left - 2.f, y, end - 34.f, y + ROW}, Act::cap);
      Text(cap > 0 ? Format(L"%d", cap) : L"---", end - 8.f, base, 13.f, cap > 0 ? TEXT : DIM, false, At::right);
      const float off = WordBox(L"OFF", end, y, cap == 0, false, Act::set, Set::cap_keep, 0);
      if (!hz.empty()) WordBox(hz, end + off + 4.f, y, cap == static_cast<int>(s.monitor_hz), false, Act::set, Set::cap_keep, static_cast<int>(s.monitor_hz));
      break;
    }
    case 6:
      Choices(left, y, {L"OFF", L"MINI", L"SIMPLE", L"ADVANCED"}, 0, static_cast<int>(s.overlay_pick), 0, Set::overlay);
      break;
    case 7:
      Choices(left, y, {L"SEGMENT", L"HUD"}, 0, static_cast<int>(s.hud_numbers), 0, Set::hud_numbers);
      break;
    case 8:
      for (int i = 0; i < link::COLOUR_COUNT; ++i) {
        const float at = left + 22.f * static_cast<float>(i), top = y + 4.f, size = ROW - 9.f;
        const bool lit = s.panel_rgb == link::COLOURS[i][0] && s.accent_rgb == link::COLOURS[i][1];
        g.target->FillRectangle({at, top, at + size, top + size}, Colour(link::COLOURS[i][0]));
        g.target->FillRectangle({at, top + size * 0.62f, at + size, top + size}, Colour(link::COLOURS[i][1]));
        g.target->DrawRectangle({at - 0.5f, top - 0.5f, at + size + 0.5f, top + size + 0.5f}, Colour(lit || Hovered(Act::set, Set::colours, i) ? TEXT : g_look.border), 1.f);
        AddHot({at - 2.f, y, at + size + 2.f, y + ROW}, Act::set, Set::colours, i);
      }
      break;
  }
}

// All nine rows in one or two columns; returns the height they take.
float DrawAllControls(float top, bool draw) {
  const int columns = g_at.w >= 600.f ? 2 : 1, rows = (9 + columns - 1) / columns;
  const float gap = 24.f, width = (Right() - PAD - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);
  for (int i = 0; draw && i < 9; ++i) DrawControl(i, PAD + (width + gap) * static_cast<float>(i % columns), top + ROW * static_cast<float>(i / columns), width);
  return ROW * static_cast<float>(rows);
}

// In place of the controls: no game, or an older HSF in it.
void DrawNoControls(float top, float height) {
  Text(g_view.game ? L"CONTROLS NEED A NEWER HSF IN THIS GAME" : L"CONTROLS SHOW WHEN A GAME RUNS", g_at.w * 0.5f, top + height * 0.5f + 4.f, 12.f, DIM, false, At::centre);
}

void DrawWindowControls(float top, float end) {
  if (!Controls()) return DrawNoControls(top, end - top);
  if (g_at.shape == Shape::square) {
    DrawAllControls(top, true);
    return;
  }
  DrawControl(0, PAD, top, Right() - PAD);
  for (int i = 0; g_more && i < MORE_ROWS; ++i) DrawControl(i + 1, PAD, top + ROW * static_cast<float>(i + 1), Right() - PAD);
  const float y = end - ROW;
  const D2D1_RECT_F button{PAD, y + 2.f, Right(), end - 2.f};
  const bool over = Hovered(Act::more);
  g.target->DrawRectangle({button.left + 0.5f, button.top + 0.5f, button.right - 0.5f, button.bottom - 0.5f}, Colour(over ? DIM : g_look.border), 1.f);
  Text(g_more ? L"FEWER CONTROLS" : L"MORE CONTROLS", g_at.w * 0.5f, y + ROW * 0.5f + SMALL * 0.36f, SMALL, over ? TEXT : DIM, false, At::centre);
  AddHot(button, Act::more);
}

// The height of the hidden controls' panel (full screen and wide windows).
float HiddenHeight() { return (Controls() ? DrawAllControls(0.f, false) : ROW) + 24.f; }

void DrawHiddenControls() {
  if (g_reveal <= 0.f) return;
  const float height = HiddenHeight(), top = g_at.h - height * g_reveal;
  const D2D1_RECT_F panel{0.f, top, g_at.w, g_at.h + height};
  // What lies under it cannot be clicked through it.
  std::erase_if(g_hot, [&](const Hot& hot) { return hot.at.bottom > top; });
  g.target->FillRectangle(panel, Colour(g_look.panel));
  Line(0.f, top, g_at.w, top, g_look.accent);
  if (Controls()) DrawAllControls(top + 12.f, true);
  else DrawNoControls(top, height);
}

// ---- Around them ----

std::wstring GameName() { return Upper(g_view.stats.game); }

std::wstring StateText() {
  const link::Stats& s = g_view.stats;
  if (!g_view.game) return L"WAITING FOR A GAME";
  if (g_view.quiet) return L"NO NEW FRAMES // PAUSED OR MINIMISED";
  static const wchar_t* const PACES[] = {L"", L" // SMOOTH", L" // UNEVEN", L" // HITCHING"};
  const std::wstring pace = PACES[std::min(static_cast<uint32_t>(s.pace), 3u)];
  if (s.generating != 0) return Wide(s.engine) + Format(L" %uX", s.multiplier) + L" // " + Wide(s.motion) + pace;
  return (s.note_kind == link::Note::problem ? L"PROBLEM" : s.enabled != 0 ? L"WAITING" : L"FRAME GENERATION OFF") + pace;
}

std::wstring Clock() {
  wchar_t clock[32] = L"";
  GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, nullptr, nullptr, clock, 32);
  return Upper(clock);
}

// The window's own buttons, from the right edge leftwards; returns where the next thing may end.
float DrawButtons(float y) {
  float x = Right();
  const auto place = [&](Act act, bool lit) {
    const D2D1_RECT_F at{x - 18.f, y - 15.f, x + 2.f, y + 7.f};
    AddHot(at, act);
    x -= 22.f;
    return std::pair<D2D1_POINT_2F, uint32_t>{{at.left + 10.f, at.top + 11.f}, Hovered(act) ? TEXT : lit ? g_look.accent : DIM};
  };
  {
    const auto [c, rgb] = place(Act::close, false);
    Line(c.x - 4.f, c.y - 4.f, c.x + 4.f, c.y + 4.f, rgb, 1.2f);
    Line(c.x - 4.f, c.y + 4.f, c.x + 4.f, c.y - 4.f, rgb, 1.2f);
  }
  if (g_full) {
    const std::wstring words = L"EXIT FULL SCREEN";
    const float width = TextWidth(words, 12.f);
    const D2D1_RECT_F at{x - width, y - 15.f, x + 2.f, y + 7.f};
    Text(words, x, y, 12.f, Hovered(Act::full) ? TEXT : DIM, false, At::right);
    AddHot(at, Act::full);
    return x - width - 12.f;
  }
  {
    // A push pin, in the accent's colour while the window stays on top.
    const auto [c, rgb] = place(Act::pin, g_pinned);
    g.target->DrawRectangle({c.x - 2.5f, c.y - 5.5f, c.x + 2.5f, c.y + 0.5f}, Colour(rgb), 1.2f);
    Line(c.x - 5.f, c.y + 0.5f, c.x + 5.f, c.y + 0.5f, rgb, 1.2f);
    Line(c.x, c.y + 0.5f, c.x, c.y + 6.f, rgb, 1.2f);
  }
  {
    // Four corners: over the monitor.
    const auto [c, rgb] = place(Act::full, false);
    for (const float dx : {-1.f, 1.f})
      for (const float dy : {-1.f, 1.f}) {
        Line(c.x + dx * 5.f, c.y + dy * 5.f, c.x + dx * 1.8f, c.y + dy * 5.f, rgb, 1.2f);
        Line(c.x + dx * 5.f, c.y + dy * 5.f, c.x + dx * 5.f, c.y + dy * 1.8f, rgb, 1.2f);
      }
  }
  return x - 4.f;
}

void DrawHeader() {
  const bool timeline = g_at.shape == Shape::timeline;
  const float SIZE = timeline ? 14.f : 12.f;
  const bool buttons = !g_full || g_mouse_awake;
  const float y = Across(g_at.shape) ? 24.f : 26.f;
  float end = Right();
  if (buttons) end = DrawButtons(y) - 4.f;
  const std::wstring api = g_view.game && g_view.stats.api[0] != '\0' ? L" // " + Wide(g_view.stats.api) : L"";
  if (Across(g_at.shape) || g_full) {
    // Game, state, clock.
    end -= Text(Clock(), end, y, SIZE, g_look.accent, false, At::right) + 16.f;
    const std::wstring game = g_view.game ? GameName() + api : L"HSF // MONITOR";
    const float left = PAD + Text(game, PAD, y, SIZE, timeline ? TEXT : DIM, timeline, At::left, (end - PAD) * 0.45f) + 16.f;
    const std::wstring state = StateText();
    const float room = end - left, width = std::min(TextWidth(state, SIZE), room);
    if (room > 40.f) Text(state, std::clamp(g_at.w * 0.5f - width * 0.5f, left, std::max(left, end - width)), y, SIZE, DIM, false, At::left, room);
    if (!timeline) Dotted(y + 10.f);
    return;
  }
  const std::wstring left = L"HSF // MONITOR";
  Text(left, PAD, y, SIZE, DIM);
  // The game's name is cut before the API is.
  const float room = end - PAD - TextWidth(left, SIZE) - 16.f, api_width = TextWidth(api, SIZE);
  Text(api, end, y, SIZE, DIM, false, At::right);
  Text(g_view.game ? GameName() : L"NO GAME", end - api_width, y, SIZE, DIM, false, At::right, room - api_width);
  Dotted(HEAD);
}

// The state in words on the left, the clock on the right.
void DrawFooter() {
  const float top = g_at.h - FOOT, y = top + 22.f;
  Dotted(top);
  const std::wstring clock = Clock();
  const float box = Box(clock, 0.f, 0.f, 13.f, 0, false);
  Box(clock, Right() - box, y, 13.f, g_look.accent);
  Text(StateText(), PAD, y, 12.f, DIM, false, At::left, Right() - PAD - box - 12.f);
}

// Works out where everything goes in g_at, which must hold the window's shape and size in units.
D2D1_RECT_F Place() {
  const float spare = std::max(0.f, g_at.h - LeastSize(g_at.shape).height);
  if (g_at.shape == Shape::timeline) {
    g_at.strip_top = 38.f;
    g_at.strip_end = 144.f;
    return {PAD, g_at.strip_end + 5.f, Right(), g_at.h - 8.f};
  }
  if (g_at.shape == Shape::wide) {
    g_at.strip_top = 38.f;
    g_at.strip_end = 38.f + (g_at.h - 52.f) * 0.34f;
    return {PAD, g_at.strip_end + 12.f, Right(), g_at.h - 12.f};
  }
  g_at.strip_top = HEAD + 1.f;
  const float end = g_at.h - (g_full ? 12.f : FOOT + 6.f);
  if (g_at.shape == Shape::square) {
    g_at.strip_end = HEAD + 60.f + spare * 0.15f;
    return {PAD, g_at.strip_end + 12.f, Right(), end - (ControlsInside(g_at.shape) ? ROW * 5.f + 12.f : 0.f)};
  }
  g_at.strip_end = HEAD + 108.f + spare * 0.25f;
  return {PAD, g_at.strip_end + 6.f, Right(), end - (ControlsInside(g_at.shape) ? ROW * 2.f + 12.f + (g_more ? ROW * MORE_ROWS : 0.f) : 0.f)};
}

void Contents(const D2D1_RECT_F& panels) {
  g_hot.clear();
  DrawHeader();
  DrawGame();
  if (g_at.shape != Shape::timeline) Dotted(g_at.strip_end);
  DrawPanels(panels);
  if (ControlsInside(g_at.shape)) {
    Dotted(panels.bottom + 5.f);
    DrawWindowControls(panels.bottom + 10.f, g_at.h - FOOT - 4.f);
  }
  if (!Across(g_at.shape) && !g_full) DrawFooter();
  if (!ControlsInside(g_at.shape)) DrawHiddenControls();
  // The window's edge, its top left corner in the accent's colour.
  g.target->DrawRectangle({0.5f, 0.5f, g_at.w - 0.5f, g_at.h - 0.5f}, Colour(g_look.border), 1.f);
  Line(0.f, 0.5f, 10.f, 0.5f, g_look.accent);
  Line(0.5f, 0.f, 0.5f, 10.f, g_look.accent);
}

// Draws into the canvas, `width` x `height` pixels. `part`: only the game's numbers and graph, the part that changes all the time; `drawn` is what
// was drawn, in pixels. The rest of the picture stays as it was.
bool DrawPicture(int width, int height, bool part, RECT* drawn) {
  const bool same = g.bitmap != nullptr && g.width == width && g.height == height;
  if (!SizeCanvas(width, height)) return false;
  g_at = LayoutFor(width, height);
  const D2D1_RECT_F panels = Place();
  RECT at{0, 0, width, height};
  if (part && same) {
    at.top = std::clamp(static_cast<LONG>(std::floor(g_at.strip_top * g_at.scale)), 0L, static_cast<LONG>(height) - 1);
    at.bottom = std::clamp(static_cast<LONG>(std::ceil((g_at.strip_end + 1.f) * g_at.scale)), at.top + 1, static_cast<LONG>(height));
  }
  if (FAILED(g.target->BindDC(g.dc, &at))) return false;
  g.target->BeginDraw();
  g.target->SetTransform(D2D1::Matrix3x2F::Scale(g_at.scale, g_at.scale) * D2D1::Matrix3x2F::Translation(0.f, -static_cast<float>(at.top)));
  g.target->Clear(D2D1::ColorF(g_look.panel));
  Contents(panels);
  if (g.target->EndDraw() == D2DERR_RECREATE_TARGET) return false;
  GdiFlush();
  *drawn = at;
  return true;
}

bool SavePicture(const wchar_t* path) {
  const DWORD bytes = static_cast<DWORD>(g.width) * static_cast<DWORD>(g.height) * 4;
  BITMAPFILEHEADER file{};
  file.bfType = 0x4D42;
  file.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
  file.bfSize = file.bfOffBits + bytes;
  BITMAPINFOHEADER info{sizeof(BITMAPINFOHEADER), g.width, -g.height, 1, 32, BI_RGB, bytes};
  FILE* out = nullptr;
  if (_wfopen_s(&out, path, L"wb") != 0 || out == nullptr) return false;
  const bool ok = fwrite(&file, sizeof(file), 1, out) == 1 && fwrite(&info, sizeof(info), 1, out) == 1 && fwrite(g.pixels, bytes, 1, out) == 1;
  fclose(out);
  return ok;
}

// ---- The window ----

wchar_t g_ini[MAX_PATH] = L"";  // %LOCALAPPDATA%\HSF\monitor.ini: one place for all games

void FindIni() {
  PWSTR local = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
    const std::wstring folder = std::wstring(local) + L"\\HSF";
    CreateDirectoryW(folder.c_str(), nullptr);
    wcscpy_s(g_ini, (folder + L"\\monitor.ini").c_str());
  }
  CoTaskMemFree(local);
}

int ReadNumber(const wchar_t* key, int fallback) {
  wchar_t text[16] = L"";
  GetPrivateProfileStringW(L"Monitor", key, L"", text, 16, g_ini);
  return text[0] != L'\0' ? _wtoi(text) : fallback;
}

void WriteNumber(const wchar_t* key, int value) { WritePrivateProfileStringW(L"Monitor", key, std::to_wstring(value).c_str(), g_ini); }

RECT g_window_rect{};  // the window's own place, kept while it is full screen

void SavePlace(HWND window) {
  RECT at{};
  if (IsIconic(window) || !GetWindowRect(window, &at)) return;
  if (g_full) at = g_window_rect;
  WriteNumber(L"X", at.left);
  WriteNumber(L"Y", at.top);
  WriteNumber(L"Width", at.right - at.left);
  WriteNumber(L"Height", at.bottom - at.top);
  WriteNumber(L"OnTop", g_pinned ? 1 : 0);
  WriteNumber(L"FullScreen", g_full ? 1 : 0);
  WriteNumber(L"MoreControls", g_more ? 1 : 0);
  WriteNumber(L"Panel", static_cast<int>(g_look.panel));
  WriteNumber(L"Accent", static_cast<int>(g_look.accent));
  WriteNumber(L"HudNumbers", g_look.hud ? 1 : 0);
}

int LeastWidth(UINT dpi) { return MulDiv(260, dpi, 96); }
int LeastHeight(UINT dpi) { return MulDiv(200, dpi, 96); }

// Draws and puts the picture on the window. `part`: only the game's numbers, which change all the time.
void Refresh(HWND window, bool part = false) {
  if (IsIconic(window)) return;
  RECT client{}, drawn{};
  GetClientRect(window, &client);
  if (client.right < 1 || client.bottom < 1 || !DrawPicture(client.right, client.bottom, part, &drawn)) return;
  InvalidateRect(window, &drawn, FALSE);
}

Hot HotAt(int px, int py) {
  const float x = static_cast<float>(px) / g_at.scale, y = static_cast<float>(py) / g_at.scale;
  // The last one drawn is on top.
  for (size_t i = g_hot.size(); i-- > 0;)
    if (Inside(g_hot[i].at, x, y)) return g_hot[i];
  return {};
}

// Where full screen goes: the whole monitor but its taskbar.
RECT FullPlace(HMONITOR monitor) {
  MONITORINFO info{sizeof(info)};
  GetMonitorInfoW(monitor, &info);
  return info.rcWork;
}

// Over the monitor the window is on, and back. Never takes the focus: the game keeps running and generating.
void SetFull(HWND window, bool full) {
  if (g_full == full) return;
  if (full) GetWindowRect(window, &g_window_rect);
  g_full = full;
  g_reveal = 0.f;
  const RECT to = full ? FullPlace(MonitorFromRect(&g_window_rect, MONITOR_DEFAULTTONEAREST)) : g_window_rect;
  SetWindowPos(window, g_pinned ? HWND_TOPMOST : HWND_NOTOPMOST, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOACTIVATE);
  SavePlace(window);
  Refresh(window);
}

// MORE CONTROLS: the window grows or shrinks by what opens, so everything else keeps its size.
void ToggleMore(HWND window) {
  g_more = !g_more;
  RECT at{};
  GetWindowRect(window, &at);
  int height = at.bottom - at.top + static_cast<int>(std::lround((g_more ? 1.f : -1.f) * ROW * static_cast<float>(MORE_ROWS) * g_at.scale));
  MONITORINFO info{sizeof(info)};
  GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info);
  height = std::clamp(height, LeastHeight(GetDpiForWindow(window)), static_cast<int>(info.rcWork.bottom - info.rcWork.top));
  const int top = std::max(std::min(static_cast<int>(at.top), static_cast<int>(info.rcWork.bottom) - height), static_cast<int>(info.rcWork.top));
  SetWindowPos(window, nullptr, at.left, g_more ? top : at.top, at.right - at.left, height, SWP_NOZORDER | SWP_NOACTIVATE);
  SavePlace(window);
  Refresh(window);
}

// The window moves by dragging it anywhere, and changes size by its edges and corners. Both by hand, not by Windows' own title bar and borders:
// those take the focus from the game, and DLSS-G makes no frames without it.
constexpr int MOVE = 16, EDGE_LEFT = 1, EDGE_RIGHT = 2, EDGE_TOP = 4, EDGE_BOTTOM = 8;
int g_drag = 0;
POINT g_drag_from{};
RECT g_drag_rect{};

int DragAt(HWND window, int x, int y) {
  if (g_full) return 0;
  RECT client{};
  GetClientRect(window, &client);
  const int edge = MulDiv(7, GetDpiForWindow(window), 96);
  const int sides = (x < edge ? EDGE_LEFT : x >= client.right - edge ? EDGE_RIGHT : 0) | (y < edge ? EDGE_TOP : y >= client.bottom - edge ? EDGE_BOTTOM : 0);
  return sides != 0 ? sides : MOVE;
}

void Dragged(HWND window) {
  POINT now{};
  GetCursorPos(&now);
  const int dx = now.x - g_drag_from.x, dy = now.y - g_drag_from.y;
  RECT r = g_drag_rect;
  if (g_drag == MOVE) {
    SetWindowPos(window, nullptr, r.left + dx, r.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return;
  }
  const UINT dpi = GetDpiForWindow(window);
  const LONG least_w = LeastWidth(dpi), least_h = LeastHeight(dpi);
  if (g_drag & EDGE_LEFT) r.left = std::min(r.left + dx, r.right - least_w);
  if (g_drag & EDGE_RIGHT) r.right = std::max(r.right + dx, r.left + least_w);
  if (g_drag & EDGE_TOP) r.top = std::min(r.top + dy, r.bottom - least_h);
  if (g_drag & EDGE_BOTTOM) r.bottom = std::max(r.bottom + dy, r.top + least_h);
  SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
  Refresh(window);
  UpdateWindow(window);
}

// What changes the picture outside the game's numbers: a click taken by HSF, another game, a new state.
bool RestChanged() {
  static link::Stats s_before;
  static bool s_game = false, s_quiet = false;
  const link::Stats& s = g_view.stats;
  const size_t from = offsetof(link::Stats, multiplier_pick);
  const bool changed = s_game != g_view.game || s_quiet != g_view.quiet || s.pid != s_before.pid || s.enabled != s_before.enabled || s.generating != s_before.generating ||
                       s.multiplier != s_before.multiplier || s.fps_cap != s_before.fps_cap || s.note_kind != s_before.note_kind ||
                       std::memcmp(reinterpret_cast<const char*>(&s) + from, reinterpret_cast<const char*>(&s_before) + from, sizeof(s) - from) != 0;
  s_before = s;
  s_game = g_view.game;
  s_quiet = g_view.quiet;
  return changed;
}

constexpr UINT_PTR TICK_TIMER = 1, SLIDE_TIMER = 2;
constexpr ULONGLONG AWAKE_MS = 2500;
ULONGLONG g_mouse_at = 0;     // when the mouse last moved over the window
bool g_mouse_over = false;
bool g_want_controls = false;  // the hidden controls should be up

void SlideControls(HWND window, bool up) {
  if (g_want_controls == up) return;
  g_want_controls = up;
  SetTimer(window, SLIDE_TIMER, 15, nullptr);
}

void Send(link::Set what, int value) { link::Send(g_shown_pid, what, value); }

void DragCap(HWND window, int px, bool done) {
  const int cap = CapAt(static_cast<float>(px) / g_at.scale);
  if (cap != g_cap_drag || done) Send(done ? link::Set::cap_keep : link::Set::cap, cap);
  g_cap_drag = cap;
  Refresh(window);
}

// Started by HSF, the monitor closes with the last game that wants it. Started by the player, it stays until the player closes it.
constexpr UINT WM_KEEP = WM_APP + 1;        // from a second start by the player: stay from now on
constexpr uint64_t STARTED_BY_HSF_MS = 60000;  // Windows may ask the player about the file first
constexpr uint64_t GAME_GONE_MS = 5000;     // a game that starts again at once keeps its window
bool g_with_game = false;

bool GameGone() {
  static uint64_t s_wanted = 0;
  const uint64_t now = GetTickCount64();
  if (s_wanted == 0 || g_asked != 0) s_wanted = now;
  return g_with_game && now - s_wanted > GAME_GONE_MS;
}

// Closed by the player, here or in HSF's menu: it does not come back with the next start of the game.
void TellClosed() {
  link::Stats stats;
  for (int i = 0; i < link::MAX_GAMES; ++i)
    if (link::Read(i, &stats) && stats.monitor_asked != 0) link::Send(stats.pid, link::Set::monitor, 0);
}

void Clicked(HWND window, const Hot& hot) {
  switch (hot.act) {
    case Act::close:
      SendMessageW(window, WM_CLOSE, 0, 0);
      return;
    case Act::pin:
      g_pinned = !g_pinned;
      SetWindowPos(window, g_pinned ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      SavePlace(window);
      Refresh(window);
      return;
    case Act::full:
      SetFull(window, !g_full);
      return;
    case Act::more:
      ToggleMore(window);
      return;
    case Act::set:
      Send(hot.what, hot.value);  // what is shown changes when HSF says it did
      return;
    default:
      return;
  }
}

void MouseMoved(HWND window, int x, int y) {
  // Windows sends a move when the window under a still mouse changes, too.
  static POINT s_last{-1, -1};
  if (x != s_last.x || y != s_last.y) {
    s_last = {x, y};
    g_mouse_at = GetTickCount64();
  }
  g_mouse_over = true;
  bool redraw = false;
  if (!g_mouse_awake && GetTickCount64() - g_mouse_at < AWAKE_MS) g_mouse_awake = redraw = true;
  if (!ControlsInside(g_at.shape)) {
    // Up when the mouse comes near the bottom, away when it leaves their panel.
    const float units = static_cast<float>(y) / g_at.scale;
    if (units > g_at.h - 46.f) SlideControls(window, true);
    else if (units < g_at.h - HiddenHeight() - 8.f) SlideControls(window, false);
  }
  const Hot over = HotAt(x, y);
  if (!over.Same(g_hover)) {
    g_hover = over;
    redraw = true;
  }
  if (redraw) Refresh(window);
  TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
  TrackMouseEvent(&track);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  const int x = GET_X_LPARAM(lparam), y = GET_Y_LPARAM(lparam);
  switch (message) {
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;  // a click leaves the focus with the game, together with WS_EX_NOACTIVATE (this alone did not)
    case WM_TIMER: {
      if (wparam == SLIDE_TIMER) {
        g_reveal = std::clamp(g_reveal + (g_want_controls ? 0.15f : -0.15f), 0.f, 1.f);
        if (g_reveal <= 0.f || g_reveal >= 1.f) KillTimer(window, SLIDE_TIMER);
        Refresh(window);
        return 0;
      }
      bool all = hsf::pc::Get(&g_pc);
      if (all) CloseMinutePart();
      // A mouse that lies still over a full screen goes to sleep, with the buttons.
      if (g_mouse_awake && GetTickCount64() - g_mouse_at >= AWAKE_MS) {
        g_mouse_awake = false;
        if (g_full) {
          if (g_mouse_over && g_reveal <= 0.f) SetCursor(nullptr);
          all = true;
        }
      }
      // While numbers come, 20 times a second; without them a slow look for a game.
      static int s_skip = 0;
      const bool slow = !g_view.game || g_view.quiet;
      if (!slow || ++s_skip >= 5) {
        s_skip = 0;
        ReadGames();
        if (GameGone()) {
          DestroyWindow(window);
          return 0;
        }
        TakeFrames();
        if (RestChanged()) all = true;
        else if (!slow && !all) Refresh(window, true);
      }
      if (all) Refresh(window);
      return 0;
    }
    case WM_LBUTTONDOWN:
      SetCapture(window);
      g_pressed = HotAt(x, y);
      if (g_pressed.act == Act::cap) {
        DragCap(window, x, false);
      } else if (g_pressed.act == Act::none) {
        g_drag = DragAt(window, x, y);
        GetCursorPos(&g_drag_from);
        GetWindowRect(window, &g_drag_rect);
        if (g_full) SlideControls(window, true);  // a tap, where there is no mouse to move
      }
      return 0;
    case WM_LBUTTONDBLCLK:
      // Two quick clicks on a button are two clicks; anywhere else they are full screen and back.
      if (HotAt(x, y).act == Act::none) SetFull(window, !g_full);
      else SendMessageW(window, WM_LBUTTONDOWN, wparam, lparam);
      return 0;
    case WM_MOUSEMOVE:
      if (g_cap_drag >= 0) DragCap(window, x, false);
      else if (g_drag != 0) Dragged(window);
      else MouseMoved(window, x, y);
      return 0;
    case WM_MOUSELEAVE:
      g_hover = {};
      g_mouse_over = g_mouse_awake = false;
      SlideControls(window, false);
      Refresh(window);
      return 0;
    case WM_LBUTTONUP: {
      const Hot released = HotAt(x, y), pressed = g_pressed;
      const bool moved = g_drag != 0;
      if (g_cap_drag >= 0) DragCap(window, x, true);
      g_pressed = {};
      ReleaseCapture();  // ends the drag too, below
      if (moved) SavePlace(window);
      if (pressed.act != Act::none && pressed.act != Act::cap && pressed.Same(released)) Clicked(window, pressed);
      return 0;
    }
    case WM_CAPTURECHANGED:
      g_drag = 0;
      g_cap_drag = -1;
      return 0;
    case WM_KEYDOWN:
      // Only when the window has the focus (Alt+Tab): a click never gives it.
      if (wparam == VK_F11) SetFull(window, !g_full);
      if (wparam == VK_ESCAPE) SetFull(window, false);
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT) {
        POINT at{};
        GetCursorPos(&at);
        ScreenToClient(window, &at);
        const int drag = DragAt(window, at.x, at.y);
        const wchar_t* shape = IDC_ARROW;
        if (HotAt(at.x, at.y).act != Act::none) shape = IDC_HAND;
        else if (drag == EDGE_LEFT || drag == EDGE_RIGHT) shape = IDC_SIZEWE;
        else if (drag == EDGE_TOP || drag == EDGE_BOTTOM) shape = IDC_SIZENS;
        else if (drag == (EDGE_LEFT | EDGE_TOP) || drag == (EDGE_RIGHT | EDGE_BOTTOM)) shape = IDC_SIZENWSE;
        else if (drag == (EDGE_RIGHT | EDGE_TOP) || drag == (EDGE_LEFT | EDGE_BOTTOM)) shape = IDC_SIZENESW;
        SetCursor(LoadCursorW(nullptr, shape));
        return TRUE;
      }
      break;
    case WM_DPICHANGED: {
      // On a monitor with another scale: the same size to the eye. Not in the middle of a drag, which keeps its own rectangle.
      const RECT* const to = reinterpret_cast<const RECT*>(lparam);
      if (g_drag == 0 && !g_full) SetWindowPos(window, nullptr, to->left, to->top, to->right - to->left, to->bottom - to->top, SWP_NOZORDER | SWP_NOACTIVATE);
      Refresh(window);
      return 0;
    }
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
      // The monitor under a full screen changed its size, or is gone, or its taskbar moved.
      if (g_full && (message == WM_DISPLAYCHANGE || wparam == SPI_SETWORKAREA)) {
        const RECT to = FullPlace(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST));
        SetWindowPos(window, nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_NOACTIVATE);
        Refresh(window);
      }
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      const HDC dc = BeginPaint(window, &paint);
      const RECT& at = paint.rcPaint;
      BitBlt(dc, at.left, at.top, at.right - at.left, at.bottom - at.top, g.dc, at.left, at.top, SRCCOPY);
      EndPaint(window, &paint);
      return 0;
    }
    case WM_KEEP:
      g_with_game = false;
      return 0;
    case WM_CLOSE:
      TellClosed();
      break;
    case WM_DESTROY:
      SavePlace(window);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

// The first place: the top right of the second monitor when there is one, else of the only one.
BOOL CALLBACK FindSecond(HMONITOR monitor, HDC, LPRECT, LPARAM out) {
  MONITORINFO info{sizeof(info)};
  if (GetMonitorInfoW(monitor, &info) && (info.dwFlags & MONITORINFOF_PRIMARY) == 0) {
    *reinterpret_cast<HMONITOR*>(out) = monitor;
    return FALSE;
  }
  return TRUE;
}

int NaturalHeight(int width) { return static_cast<int>(std::lround(LeastSize(Shape::narrow).height * static_cast<float>(width) / 400.f)); }

RECT FirstPlace() {
  HMONITOR monitor = nullptr;
  EnumDisplayMonitors(nullptr, nullptr, FindSecond, reinterpret_cast<LPARAM>(&monitor));
  if (monitor == nullptr) monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO info{sizeof(info)};
  GetMonitorInfoW(monitor, &info);
  UINT dpi = 96, dpi_y = 96;
  GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi, &dpi_y);
  const int width = MulDiv(400, dpi, 96), gap = MulDiv(24, dpi, 96);
  return {info.rcWork.right - gap - width, info.rcWork.top + gap, info.rcWork.right - gap, info.rcWork.top + gap + NaturalHeight(width)};
}

RECT StartPlace() {
  const int width = ReadNumber(L"Width", 0), height = ReadNumber(L"Height", 0);
  if (width <= 0) return FirstPlace();
  const int x = ReadNumber(L"X", 0), y = ReadNumber(L"Y", 0);
  const RECT saved{x, y, x + std::clamp(width, 200, 8000), y + (height > 0 ? std::clamp(height, 150, 8000) : NaturalHeight(width))};
  // Its monitor may be gone since.
  return MonitorFromRect(&saved, MONITOR_DEFAULTTONULL) != nullptr ? saved : FirstPlace();
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const wchar_t* picture = nullptr;
  int picture_width = 400, picture_height = 0, picture_seconds = 4;
  int count = 0;
  LPWSTR* const args = CommandLineToArgvW(GetCommandLineW(), &count);
  for (int i = 1; args != nullptr && i < count; ++i) {
    const auto next = [&] { return i + 1 < count ? args[i + 1] : L""; };
    if (wcscmp(args[i], L"--picture") == 0 && i + 1 < count) picture = args[i + 1];
    if (wcscmp(args[i], L"--width") == 0) picture_width = std::clamp(_wtoi(next()), 100, 8000);
    if (wcscmp(args[i], L"--height") == 0) picture_height = std::clamp(_wtoi(next()), 100, 8000);
    if (wcscmp(args[i], L"--seconds") == 0) picture_seconds = std::clamp(_wtoi(next()), 1, 120);
    if (wcscmp(args[i], L"--full") == 0) g_full = true;
    if (wcscmp(args[i], L"--more") == 0) g_more = true;
    if (wcscmp(args[i], L"--controls") == 0) g_reveal = 1.f;
  }

  if (picture == nullptr) {
    g_full = g_more = false;
    g_reveal = 0.f;
    // One window: a second start brings the open one to the front. HSF never starts a second one, so that is the player.
    CreateMutexW(nullptr, FALSE, link::OPEN_MUTEX);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      if (const HWND open = FindWindowW(CLASS_NAME, nullptr)) {
        PostMessageW(open, WM_KEEP, 0, 0);
        ShowWindow(open, SW_SHOWNOACTIVATE);
        SetWindowPos(open, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      }
      return 0;
    }
  }
  if (!StartDrawing()) {
    if (picture == nullptr) MessageBoxW(nullptr, L"HSF Monitor could not start Direct2D.", TITLE, MB_ICONERROR);
    return 1;
  }
  if (picture != nullptr) {
    ReadGames();
    hsf::pc::Start(true);
    // A few readings, so the graphs have a line.
    for (const ULONGLONG end = GetTickCount64() + picture_seconds * 1000ull; GetTickCount64() < end; Sleep(50)) {
      if (hsf::pc::Get(&g_pc)) CloseMinutePart();
      ReadGames();
      TakeFrames();
    }
    RECT drawn{};
    const bool ok = DrawPicture(picture_width, picture_height > 0 ? picture_height : NaturalHeight(picture_width), false, &drawn) && SavePicture(picture);
    hsf::pc::Stop();
    return ok ? 0 : 1;
  }

  (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  FindIni();
  g_pinned = ReadNumber(L"OnTop", 1) != 0;
  g_more = ReadNumber(L"MoreControls", 0) != 0;
  g_look.SetColours(static_cast<uint32_t>(ReadNumber(L"Panel", link::COLOURS[0][0])), static_cast<uint32_t>(ReadNumber(L"Accent", link::COLOURS[0][1])));
  g_look.hud = ReadNumber(L"HudNumbers", 1) != 0;
  ReadGames();
  g_with_game = g_asked > 1 && GetTickCount64() - g_asked < STARTED_BY_HSF_MS;
  hsf::pc::Start(false);
  WNDCLASSEXW wc{sizeof(wc)};
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = instance;
  wc.lpszClassName = CLASS_NAME;
  wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_MONITOR));
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  RegisterClassExW(&wc);
  const RECT at = StartPlace();
  g_window_rect = at;
  const HWND window = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_NOACTIVATE | (g_pinned ? WS_EX_TOPMOST : 0), CLASS_NAME, TITLE, WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX, at.left, at.top,
                                      at.right - at.left, at.bottom - at.top, nullptr, nullptr, instance, nullptr);
  if (window == nullptr) return 1;
  const bool was_full = ReadNumber(L"FullScreen", 0) != 0;
  Refresh(window);
  ShowWindow(window, SW_SHOWNOACTIVATE);
  if (was_full) SetFull(window, true);
  SetTimer(window, TICK_TIMER, 50, nullptr);
  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  hsf::pc::Stop();
  return 0;
}
