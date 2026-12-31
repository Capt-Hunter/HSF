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
//                                   [--controls] [--seconds <of graph>] [--page list|report|timeline|compare]
// --sessions <folder>               recorded sessions from there instead of %LOCALAPPDATA%\HSF\Sessions (for tests)
#include <windows.h>
#include <windowsx.h>

#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../monitor_link.h"
#include "canvas.h"
#include "monitor_res.h"
#include "pc_stats.h"
#include "recorder.h"
#include "session_view.h"

namespace {

using namespace hsf::canvas;
namespace link = hsf::monitor;
namespace pages = hsf::pages;

constexpr const wchar_t* CLASS_NAME = hsf::monitor::WINDOW_CLASS;
constexpr const wchar_t* TITLE = L"HSF Monitor";

constexpr uint64_t QUIET_MS = 2000;  // no new numbers for this long: the game is paused, loading or minimised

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
  std::vector<float> sorted;
  sorted.reserve(now.size());
  for (float v : now)
    if (std::isfinite(v)) sorted.push_back(v);
  if (sorted.empty()) return;
  std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
  const float median = sorted[sorted.size() / 2];
  for (size_t i = now.size() - fresh; i < now.size(); ++i) {
    if (!std::isfinite(now[i])) continue;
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
enum class Act { none, pin, close, full, more, set, cap, record, sessions, live, page, saved_open, saved_delete, saved_away };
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

// ---- Recording ----

hsf::session::Recorder g_recorder;
// What the line at the bottom says after a recording.
struct Saved {
  ULONGLONG at = 0;         // 0: nothing to say
  std::wstring path;        // empty: nothing was kept, and `title` says why
  std::wstring title;
  hsf::session::Summary numbers;
} g_saved;
constexpr ULONGLONG SAVED_MS = 20000;

bool Paged() { return pages::Shown() != pages::Page::none; }
// An older HSF does not count its frames, so it cannot be recorded.
bool CanRecord() { return g_view.game && g_view.stats.frames_total != 0; }

hsf::session::Pc ForSession(const hsf::pc::Reading& r) {
  hsf::session::Pc pc;
  pc.gpu_load = r.gpu_load;
  pc.gpu_temp = r.gpu_temp;
  pc.gpu_mhz = r.gpu_mhz;
  pc.gpu_watts = r.gpu_watts;
  pc.vram_used = r.vram_used;
  pc.vram_total = r.vram_total;
  pc.cpu_load = r.cpu_load;
  pc.cpu_top = r.cpu_top;
  pc.cpu_temp = r.cpu_temp;
  pc.cpu_mhz = r.cpu_mhz;
  pc.cpu_watts = r.cpu_watts;
  pc.ram_used = r.ram_used;
  pc.ram_total = r.ram_total;
  return pc;
}

void StopRecording() {
  if (!g_recorder.Running()) return;
  const bool failed = g_recorder.Failed();
  g_saved = {};
  g_saved.at = GetTickCount64();
  if (g_recorder.Stop(&g_saved.path, &g_saved.numbers)) g_saved.title = failed ? L"SAVED UP TO A DISK ERROR" : L"SESSION SAVED";
  else g_saved.title = failed ? L"COULD NOT WRITE THE RECORDING" : L"TOO SHORT, NOT SAVED";
  if (Paged()) pages::Reload();
}

void ToggleRecording() {
  if (g_recorder.Running()) return StopRecording();
  if (!CanRecord()) return;
  g_saved = {};
  const auto snapshot = std::make_shared<hsf::pc::Snapshot>();
  const bool ok = g_recorder.Start(g_shown_pid, pages::Folder(), g_pc.now.gpu_name, g_pc.now.cpu_name, [snapshot](hsf::session::Pc* out) {
    if (!hsf::pc::Get(snapshot.get())) return false;
    *out = ForSession(snapshot->now);
    return true;
  });
  if (ok) return;
  g_saved.at = GetTickCount64();
  g_saved.title = L"COULD NOT START THE RECORDING";
}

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
constexpr int CONTROL_ROWS = MORE_ROWS + 1;

bool Across(Shape shape) { return shape == Shape::wide || shape == Shape::timeline; }
bool ControlsInside(Shape shape, bool full = g_full) { return !full && !Across(shape); }

D2D1_SIZE_F LeastSize(Shape shape, bool full = g_full) {
  // As large as the pages, so both have the same scale and the header stays where it is.
  if (shape == Shape::timeline) return {pages::WIDTH, pages::HEIGHT};
  if (shape == Shape::wide) return {640.f, 360.f};
  if (shape == Shape::square) return {680.f, HEAD + 66.f + 232.f + 12.f + (ControlsInside(shape, full) ? ROW * 5.f + 12.f : 0.f) + FOOT};
  return {400.f, HEAD + 112.f + 212.f + 8.f + (ControlsInside(shape, full) ? ROW * 2.f + 12.f + (g_more ? ROW * MORE_ROWS : 0.f) : 0.f) + FOOT};
}

// The live numbers in a window of this size.
Layout LiveLayout(int width, int height, bool full) {
  Layout l;
  const float shape = static_cast<float>(width) / static_cast<float>(std::max(height, 1));
  // The timeline's text is small: a window under its own size in pixels gets four across.
  const bool big = full || (width >= 960 && height >= 540);
  l.shape = shape >= 1.5f ? (big ? Shape::timeline : Shape::wide) : shape >= 1.05f ? Shape::square : Shape::narrow;
  const D2D1_SIZE_F least = LeastSize(l.shape, full);
  l.scale = std::min(static_cast<float>(width) / least.width, static_cast<float>(height) / least.height);
  l.w = static_cast<float>(width) / l.scale;
  l.h = static_cast<float>(height) / l.scale;
  return l;
}

Layout LayoutFor(int width, int height) {
  if (!Paged()) return LiveLayout(width, height, g_full);
  Layout l;
  l.shape = Shape::timeline;
  l.scale = std::min(static_cast<float>(width) / pages::WIDTH, static_cast<float>(height) / pages::HEIGHT);
  l.w = static_cast<float>(width) / l.scale;
  l.h = static_cast<float>(height) / l.scale;
  return l;
}

float Right() { return g_at.w - PAD; }
void Dotted(float y) { g.target->DrawLine({PAD, y}, {Right(), y}, Colour(g_look.border), 1.f, g.dots.Get()); }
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
  std::wstring out, out_ms, times, base, base_ms, low;  // times: the multiplier, empty while nothing is generated
  uint32_t out_colour = DIM, colour = DIM;
};

GameNumbers ReadNumbers() {
  const link::Stats& s = g_view.stats;
  GameNumbers n;
  const bool on = s.generating != 0;
  n.out = on ? Format(L"%.0f", s.out_fps) : L"OFF";
  n.out_ms = on && s.out_fps > 0.f ? Format(L"%.1f MS", 1000.f / s.out_fps) : L"-- MS";
  if (on) n.times = Format(L"%uX", s.multiplier);
  n.base = Format(L"%.0f", s.base_fps);
  n.base_ms = s.base_fps > 0.f ? Format(L"%.1f MS", 1000.f / s.base_fps) : L"-- MS";
  n.low = s.low_fps > 0.f ? Format(L"%.0f", s.low_fps) : L"";
  n.colour = g_view.quiet ? DIM : TEXT;
  n.out_colour = g_view.quiet ? DIM : on ? TEXT : s.note_kind == link::Note::problem ? RED : DIM;
  return n;
}

// A number and its two small lines, with the multiplier over them when there is one. Returns the room all take, the same for any number of as many digits,
// so nothing beside them shakes.
float NumberWithLines(float x, float y, float height, const std::wstring& number, uint32_t rgb, const std::wstring& upper, const std::wstring& lower, float size,
                      bool draw = true, const std::wstring& times = {}) {
  const float digits = Number(number, x, y, height, rgb, draw), least = Number(number.size() < 3 ? L"00" : L"000", 0.f, 0.f, height, 0, false);
  const float gap = height * 0.1f + 4.f;
  if (draw && !times.empty()) Text(times, x + digits + gap, y - size * 2.34f, size * 1.1f, g_view.quiet ? DIM : g_look.accent, true);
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
  const uint32_t n = std::min(s.frame_count, link::FRAMES);
  if (n < 2) return;
  std::vector<float> sorted;
  sorted.reserve(n);
  for (uint32_t i = 0; i < n; ++i)
    if (std::isfinite(s.frames[i])) sorted.push_back(s.frames[i]);
  if (sorted.empty()) return;
  std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
  const float median = std::max(sorted[sorted.size() / 2], 0.01f), most = median * 2.5f, step = width / static_cast<float>(link::FRAMES - 1);
  const float x0 = at.right - step * static_cast<float>(n - 1);
  const auto y_of = [&](float ms) { return at.bottom - std::clamp(ms / most, 0.f, 1.f) * height; };
  for (uint32_t i = 1; i < n; ++i) {
    if (!std::isfinite(s.frames[i - 1]) || !std::isfinite(s.frames[i])) continue;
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
    float x = PAD + NumberWithLines(PAD, base, big, n.out, n.out_colour, L"FG FPS", n.out_ms, size, true, n.times) + 22.f;
    const float upper = base - big + lesser;
    float width = NumberWithLines(x, upper, lesser, n.base, n.colour, L"BASE", n.base_ms, size * 0.9f);
    if (!n.low.empty()) width = std::max(width, NumberWithLines(x, base, lesser, n.low, n.colour, L"1%", L"LOW", size * 0.9f));
    x += width + 22.f;
    DrawFramesOrNote({x, top + high * 0.1f, Right(), end - high * 0.1f});
    return;
  }
  if (g_at.shape == Shape::square) {
    const float y = top + high * 0.5f + 17.f;
    float x = PAD + NumberWithLines(PAD, y, 34.f, n.out, n.out_colour, L"FG FPS", n.out_ms, 12.f, true, n.times) + 16.f;
    x += NumberWithLines(x, y, 20.f, n.base, n.colour, L"BASE", n.base_ms, 12.f) + 14.f;
    if (!n.low.empty()) x += NumberWithLines(x, y, 20.f, n.low, n.colour, L"1%", L"LOW", 12.f);
    DrawFramesOrNote({x, top + 8.f, Right(), end - 8.f});
    return;
  }
  const float y = top + 46.f;
  NumberWithLines(PAD, y, 36.f, n.out, n.out_colour, L"FG FPS", n.out_ms, 12.f, true, n.times);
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

void DrawPanel(const Panel& p, const D2D1_RECT_F& at) {
  const std::wstring load = p.load >= 0.f ? Format(L"%.0f", p.load) : L"--";
  const float width = at.right - at.left;
  if (g_at.shape == Shape::narrow) {
    // Name and load beside the graph, the readings under both.
    const float graph = at.left + 100.f, low = at.bottom - 19.f, mid = (at.top + low) * 0.5f + 6.f;
    Text(p.name, at.left, mid, 15.f, p.rgb, true);
    const float sign = Text(L"%", graph - 10.f, mid, 12.f, p.rgb, false, At::right);
    Number(load, graph - 13.f - sign - Number(load, 0.f, 0.f, 14.f, 0, false), mid, 14.f, p.rgb);
    DrawLoad(*p.line, {graph, at.top + 2.f, at.right, low}, p.rgb, 100.f, 0.16f, hsf::pc::HISTORY);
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
  DrawLoad(*p.line, {at.left, head + 8.f, at.right, low}, p.rgb, 100.f, 0.16f, hsf::pc::HISTORY);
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
  Text(n.times, beside, base - 45.f, 30.f, g_view.quiet ? DIM : g_look.accent, true);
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
    DrawLoad(lane.line, graph, first ? g_look.accent : TEXT, lane.most, first ? 0.16f : 0.09f, hsf::pc::HISTORY);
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

// REC, with the recording's length while it runs; its left edge on `x`. Returns its width.
float RecordButton(float x, float y, bool draw = true) {
  const bool on = g_recorder.Running(), can = on || CanRecord();
  const std::wstring text = on ? L"REC " + hsf::session::Length(g_recorder.Seconds()) : std::wstring(L"REC");
  const float width = TextWidth(text, SMALL, on) + 26.f;
  if (!draw) return width;
  const bool over = can && Hovered(Act::record);
  const uint32_t rgb = on ? RED : !can ? g_look.border : over ? TEXT : DIM;
  const float middle = y + ROW * 0.5f;
  Outline({x, y + 2.f, x + width, y + ROW - 3.f}, on ? RED : !can ? g_look.line : over ? DIM : g_look.border);
  g.target->FillEllipse({{x + 11.f, middle - 0.5f}, 3.6f, 3.6f}, Colour(can ? RED : g_look.border, on || over ? 1.f : 0.7f));
  Text(text, x + 20.f, middle + SMALL * 0.36f, SMALL, rgb, on);
  if (can) AddHot({x, y + 2.f, x + width, y + ROW - 3.f}, Act::record);
  return width;
}

// The FPS cap's bar, remembered so a drag knows what each place on it means.
D2D1_RECT_F g_cap_bar{};

int CapAt(float x) {
  const link::Stats& s = g_view.stats;
  if (s.cap_max <= s.cap_min) return static_cast<int>(s.cap_min);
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
      Choices(left, y, {L"DLSS-G", L"XEMFG", L"ANR"}, 0, static_cast<int>(s.engine_pick), s.engine_off, Set::engine);
      {
        const float at = left + TextWidth(L"DLSS-G", SMALL) + TextWidth(L"XEMFG", SMALL) + TextWidth(L"ANR", SMALL) + 51.f;
        if (s.engine_pick != s.engine_running) Text(L"RESTART THE GAME", at, base, 12.f, AMBER, false, At::left, x + width - at);
        else if (s.engine_pick == 0) Text(L"XEMFG RECOMMENDED", at, base, 12.f, DIM, false, At::left, x + width - at);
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

// All rows in one or two columns; returns the height they take.
float DrawAllControls(float top, bool draw) {
  const int count = CONTROL_ROWS, columns = g_at.w >= 600.f ? 2 : 1, rows = (count + columns - 1) / columns;
  const float gap = 24.f, width = (Right() - PAD - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);
  for (int i = 0; draw && i < count; ++i) DrawControl(i, PAD + (width + gap) * static_cast<float>(i % columns), top + ROW * static_cast<float>(i / columns), width);
  return ROW * static_cast<float>(rows);
}

// In place of the controls: no game, or an older HSF in it.
void DrawNoControls(float top, float height) {
  Text(g_view.game ? L"CONTROLS NEED A NEWER HSF IN THIS GAME" : L"CONTROLS SHOW WHEN A GAME RUNS", g_at.w * 0.5f, top + height * 0.5f + 4.f, 12.f, DIM, false, At::centre);
}

void DrawWindowControls(float top, float end) {
  if (!Controls()) {
    DrawNoControls(top, end - top);
    return;
  }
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

// After a recording: what was saved, to open or to throw away.
void DrawSaved() {
  if (g_saved.at == 0) return;
  const float height = Across(g_at.shape) ? 52.f : 62.f, top = g_at.h - height;  // whole rows of the controls under it
  std::erase_if(g_hot, [&](const Hot& hot) { return hot.at.bottom > top; });
  g.target->FillRectangle({0.f, top, g_at.w, g_at.h}, Colour(g_look.panel));
  Line(0.f, top, g_at.w, top, g_look.accent);
  const bool kept = !g_saved.path.empty();
  Text(g_saved.title, PAD, top + (kept ? 22.f : 31.f), 15.f, kept ? TEXT : AMBER, true);
  float x = Right();
  const auto button = [&](const wchar_t* text, Act act, bool lit) {
    x -= TextWidth(text, SMALL) + 12.f;
    WordBox(text, x, top + (kept ? 4.f : 15.f), lit, false, act, link::Set::enabled, 0);
    x -= 5.f;
  };
  button(kept ? L"LATER" : L"OK", Act::saved_away, false);
  if (!kept) return;
  button(L"DELETE", Act::saved_delete, false);
  button(L"OPEN", Act::saved_open, true);
  const hsf::session::Summary& n = g_saved.numbers;
  Text(hsf::session::Length(n.seconds) + Format(L" // %.0f FPS // 1%% LOW %.0f // ", n.base_fps, n.low_fps) + hsf::session::Hitches(n.hitches), PAD, top + 41.f, 12.5f, DIM, false, At::left,
       Right() - PAD);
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
  if (g_full) return x - 4.f;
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

// The clock, in room that fits any time of the day: what stands left of it keeps its place.
float ClockWidth() {
  SYSTEMTIME late{};
  late.wYear = 2026, late.wMonth = late.wDay = 1, late.wHour = 22;
  wchar_t clock[32] = L"";
  GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &late, nullptr, clock, 32);
  for (wchar_t& c : clock)
    if (c >= L'0' && c <= L'9') c = L'0';
  return std::max(TextWidth(Upper(clock), 14.f), TextWidth(Clock(), 14.f));
}

// The right end of the header, the same in every window and on every page so nothing in it moves: REC, LIVE, SESSIONS, the clock and the window's buttons.
// What grows or comes and goes (REC's length, EXIT FULL SCREEN) does so on the left. Returns its left edge.
constexpr float HEAD_Y = 24.f;
float DrawStrip(bool clock) {
  const float y = HEAD_Y - 16.f;
  float x = Right() - 30.f;
  if (!g_full || g_mouse_awake) x = DrawButtons(HEAD_Y) - 4.f;
  if (clock) {
    Text(Clock(), x, HEAD_Y, 14.f, g_look.accent, false, At::right);
    x -= ClockWidth() + 12.f;
  }
  const auto word = [&](const wchar_t* text, Act act, bool lit) {
    x -= TextWidth(text, SMALL) + 12.f;
    WordBox(text, x, y, lit, false, act, link::Set::enabled, 0);
    x -= 5.f;
  };
  word(L"SESSIONS", Act::sessions, Paged());
  word(L"LIVE", Act::live, !Paged());
  x -= RecordButton(0.f, 0.f, false);
  RecordButton(x, y);
  x -= 12.f;
  if (g_full) {
    const std::wstring words = L"EXIT FULL SCREEN";
    const float width = TextWidth(words, 12.f);
    if (g_mouse_awake) {
      Text(words, x, HEAD_Y, 12.f, Hovered(Act::full) ? TEXT : DIM, false, At::right);
      AddHot({x - width, HEAD_Y - 15.f, x + 2.f, HEAD_Y + 7.f}, Act::full);
    }
    x -= width + 12.f;
  }
  return x;
}

// Small windows have their clock at the bottom, and a page opened from one has none.
bool g_pages_clock = true;

void DrawPagesHeader() {
  const float end = DrawStrip(g_full || g_pages_clock);
  Text(pages::Title(), PAD, HEAD_Y, 14.f, TEXT, true, At::left, end - PAD);
}

void DrawHeader() {
  const bool timeline = g_at.shape == Shape::timeline, across = Across(g_at.shape);
  const float size = timeline ? 14.f : 12.f, end = DrawStrip(across || g_full);
  // The API only where there is room for it.
  const std::wstring api = g_view.game && g_at.shape != Shape::narrow && g_view.stats.api[0] != '\0' ? L" // " + Wide(g_view.stats.api) : L"";
  const std::wstring game = g_view.game ? GameName() + api : L"HSF // MONITOR";
  if (across || g_full) {
    const float left = PAD + Text(game, PAD, HEAD_Y, size, timeline ? TEXT : DIM, timeline, At::left, (end - PAD) * 0.55f) + 16.f;
    const std::wstring state = StateText();
    const float room = end - left, width = std::min(TextWidth(state, size), room);
    if (room > 40.f) Text(state, std::clamp(g_at.w * 0.5f - width * 0.5f, left, std::max(left, end - width)), HEAD_Y, size, DIM, false, At::left, room);
  } else {
    Text(game, PAD, HEAD_Y, size, DIM, false, At::left, end - PAD);
  }
  if (!timeline) Dotted(across || g_full ? HEAD_Y + 10.f : HEAD);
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

// The window's edge, its top left corner in the accent's colour.
void DrawEdge() {
  g.target->DrawRectangle({0.5f, 0.5f, g_at.w - 0.5f, g_at.h - 0.5f}, Colour(g_look.border), 1.f);
  Line(0.f, 0.5f, 10.f, 0.5f, g_look.accent);
  Line(0.5f, 0.f, 0.5f, 10.f, g_look.accent);
}

void Contents(const D2D1_RECT_F& panels) {
  g_hot.clear();
  if (Paged()) {
    DrawPagesHeader();
    pages::Draw(g_at.w, g_at.h, 38.f);
    DrawSaved();
    DrawEdge();
    return;
  }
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
  DrawSaved();
  DrawEdge();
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

std::wstring g_ini;  // %LOCALAPPDATA%\HSF\monitor.ini: one place for all games

void FindIni() {
  PWSTR local = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
    const std::wstring folder = std::wstring(local) + L"\\HSF";
    CreateDirectoryW(folder.c_str(), nullptr);
    g_ini = folder + L"\\monitor.ini";
  }
  CoTaskMemFree(local);
}

int ReadNumber(const wchar_t* key, int fallback) {
  wchar_t text[16] = L"";
  GetPrivateProfileStringW(L"Monitor", key, L"", text, 16, g_ini.c_str());
  return text[0] != L'\0' ? _wtoi(text) : fallback;
}

void WriteNumber(const wchar_t* key, int value) { WritePrivateProfileStringW(L"Monitor", key, std::to_wstring(value).c_str(), g_ini.c_str()); }

RECT g_window_rect{};  // the window's own place, kept while it is full screen
RECT g_live_rect{};    // the same for the live numbers, kept while the pages have a larger window
bool g_grew = false;   // they do
RECT g_grown_rect{};   // the larger one, as it was made

// The display the player put the window on. When it goes (a TV that is turned off), Windows moves the window to another one; HSF Monitor goes back when it returns.
// Known by the display's own device path, as \\.\DISPLAY2 can be another display after a reconnect.
std::wstring g_home;
RECT g_home_rect{};     // the window's own small place there
bool g_away = false;    // it is off: the window waits on another display
bool g_placing = false; // HSF Monitor moves the window itself: Windows' proposal for another scale is not for it

std::wstring DisplayName(HMONITOR monitor) {
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (monitor == nullptr || !GetMonitorInfoW(monitor, &info)) return {};
  DISPLAY_DEVICEW device{sizeof(device)};
  if (EnumDisplayDevicesW(info.szDevice, 0, &device, EDD_GET_DEVICE_INTERFACE_NAME) && device.DeviceID[0] != L'\0') return device.DeviceID;
  return info.szDevice;
}

HMONITOR FindDisplay(const std::wstring& name) {
  struct Search {
    const std::wstring& name;
    HMONITOR found = nullptr;
  } search{name};
  if (name.empty()) return nullptr;
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM out) -> BOOL {
    Search& s = *reinterpret_cast<Search*>(out);
    if (DisplayName(monitor) == s.name) s.found = monitor;
    return s.found == nullptr;
  }, reinterpret_cast<LPARAM>(&search));
  return search.found;
}

// `at` moved, and made smaller if it must be, so that it is on `monitor`. As it is when it already is.
RECT MoveOnto(HMONITOR monitor, const RECT& at) {
  MONITORINFO info{sizeof(info)};
  if (MonitorFromRect(&at, MONITOR_DEFAULTTONULL) == monitor || !GetMonitorInfoW(monitor, &info)) return at;
  const RECT& work = info.rcWork;
  const LONG width = std::min(at.right - at.left, work.right - work.left), height = std::min(at.bottom - at.top, work.bottom - work.top);
  const LONG x = std::clamp(at.left, work.left, work.right - width), y = std::clamp(at.top, work.top, work.bottom - height);
  return {x, y, x + width, y + height};
}

// `picked`: the player moved the window, so where it is now is its display. Anything else, while its own display is off, keeps that one.
void SavePlace(HWND window, bool picked = false) {
  RECT at{};
  if (IsIconic(window) || !GetWindowRect(window, &at)) return;
  if (g_full) at = g_window_rect;
  if (g_grew) at = g_live_rect;
  if (g_away && !picked) {
    at = g_home_rect;
  } else {
    const std::wstring name = DisplayName(g_full ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : MonitorFromRect(&at, MONITOR_DEFAULTTONEAREST));
    if (!name.empty()) g_home = name;
    g_home_rect = at;
    g_away = false;
  }
  WritePrivateProfileStringW(L"Monitor", L"Display", g_home.c_str(), g_ini.c_str());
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

void SlideControls(HWND window, bool up);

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

void PlaceWindow(HWND window, const RECT& to) {
  g_placing = true;
  SetWindowPos(window, nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_NOACTIVATE);
  g_placing = false;
}

// The pages need a larger window than the small one the numbers fit in. It grows from its top right corner and keeps its scale, so the header's buttons
// stay under the mouse, inside its monitor; after the pages it gets its place back.
RECT PagesPlace(HWND window, const RECT& live) {
  MONITORINFO info{sizeof(info)};
  if (!GetMonitorInfoW(MonitorFromRect(&live, MONITOR_DEFAULTTONEAREST), &info)) return live;
  const RECT& work = info.rcWork;
  const Layout now = LiveLayout(live.right - live.left, live.bottom - live.top, false);
  g_pages_clock = Across(now.shape);
  if (now.shape == Shape::timeline) return live;
  const float scale = std::max(now.scale, static_cast<float>(GetDpiForWindow(window)) / 96.f);
  const LONG width = std::min(std::lround(pages::WIDTH * scale), work.right - work.left), height = std::min(std::lround(pages::HEIGHT * scale), work.bottom - work.top);
  const LONG x = std::clamp(live.right - width, work.left, work.right - width), y = std::clamp(live.top, work.top, work.bottom - height);
  return {x, y, x + width, y + height};
}

// After a page was opened, or the last one closed.
void PagesChanged(HWND window, bool before) {
  if (before == Paged()) return Refresh(window);
  g_hover = {};
  SlideControls(window, false);
  if (!g_full) GetWindowRect(window, &g_window_rect);
  if (Paged()) {
    g_live_rect = g_window_rect;
    g_window_rect = g_grown_rect = PagesPlace(window, g_live_rect);
    g_grew = std::memcmp(&g_window_rect, &g_live_rect, sizeof(RECT)) != 0;
  } else {
    if (g_grew) {
      // Moved meanwhile: the small one goes along.
      OffsetRect(&g_live_rect, g_window_rect.right - g_grown_rect.right, g_window_rect.top - g_grown_rect.top);
      g_window_rect = g_live_rect;
    }
    g_grew = false;
  }
  const RECT& to = g_window_rect;
  if (!g_full) SetWindowPos(window, nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_NOACTIVATE);
  Refresh(window);
}

// A display went, came or changed: back to the window's own display when that is there, else a place on one that is.
void FollowDisplays(HWND window) {
  if (IsIconic(window) || g_home.empty()) return;
  const HMONITOR home = FindDisplay(g_home), now = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  if (home == nullptr || g_away || now != home) {
    const HMONITOR to = home != nullptr ? home : now;
    const bool lost = home == nullptr && !g_away;
    g_away = home == nullptr;
    if (home != nullptr || lost) {
      // From its own display's place each time, also the one it has while it is full screen.
      const RECT live = MoveOnto(to, g_home_rect);
      g_window_rect = live;
      if (g_grew) {
        g_live_rect = live;
        g_window_rect = g_grown_rect = PagesPlace(window, live);
      }
      if (!g_full) PlaceWindow(window, g_window_rect);
    }
  }
  if (g_full) PlaceWindow(window, FullPlace(home != nullptr ? home : MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)));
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
                       std::memcmp(reinterpret_cast<const char*>(&s) + from, reinterpret_cast<const char*>(&s_before) + from, offsetof(link::Stats, frames_total) - from) != 0;
  s_before = s;
  s_game = g_view.game;
  s_quiet = g_view.quiet;
  return changed;
}

// The same for a recording: its clock, its end, and the line about it that goes away.
bool RecordingChanged() {
  static int s_second = -1;
  static bool s_saved = false;
  if (g_recorder.Running() && (g_recorder.GameGone() || g_recorder.Failed())) StopRecording();
  if (g_saved.at != 0 && g_view.game && GetTickCount64() - g_saved.at > SAVED_MS) g_saved = {};
  const int second = g_recorder.Running() ? static_cast<int>(g_recorder.Seconds()) : -1;
  const bool saved = g_saved.at != 0, changed = second != s_second || saved != s_saved;
  s_second = second;
  s_saved = saved;
  return changed;
}

constexpr UINT_PTR TICK_TIMER = 1, SLIDE_TIMER = 2, DISPLAY_TIMER = 3;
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
  // A recording is ended first, and the line about it waits for the player.
  return g_with_game && !g_recorder.Running() && g_saved.at == 0 && !Paged() && now - s_wanted > GAME_GONE_MS;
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
    case Act::record:
      ToggleRecording();
      Refresh(window);
      return;
    case Act::sessions:
    case Act::live:
    case Act::page:
    case Act::saved_open: {
      const bool before = Paged();
      if (hot.act == Act::sessions) pages::Open(pages::Page::list);
      if (hot.act == Act::live) pages::Open(pages::Page::none);
      if (hot.act == Act::page) pages::Click(hot.value);
      if (hot.act == Act::saved_open) {
        pages::Reload();
        pages::OpenSession(std::exchange(g_saved, {}).path);
      }
      PagesChanged(window, before);
      return;
    }
    case Act::saved_delete:
      if (!pages::Delete(g_saved.path)) {
        g_saved.title = L"COULD NOT DELETE IT";
        Refresh(window);
        return;
      }
      [[fallthrough]];
    case Act::saved_away:
      g_saved = {};
      Refresh(window);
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
  if (Paged()) {
    if (pages::Hover(static_cast<float>(x) / g_at.scale, static_cast<float>(y) / g_at.scale)) redraw = true;
  } else if (!ControlsInside(g_at.shape)) {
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

bool g_page_drag = false;  // the mouse moves something on a page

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
      if (wparam == DISPLAY_TIMER) {
        if (g_drag != 0) return 0;  // after the drag
        KillTimer(window, DISPLAY_TIMER);
        FollowDisplays(window);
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
        else if (!slow && !all && !Paged()) Refresh(window, true);
      }
      const bool recording = RecordingChanged();
      if (Paged()) {
        // Nothing moves on a page but its clock and what it says.
        static std::wstring s_clock;
        std::wstring clock = Clock();
        all = pages::Tick() || clock != s_clock;
        s_clock = std::move(clock);
      }
      if (all || recording) Refresh(window);
      return 0;
    }
    case WM_LBUTTONDOWN:
      SetCapture(window);
      g_pressed = HotAt(x, y);
      if (g_pressed.act == Act::cap) {
        DragCap(window, x, false);
      } else if (g_pressed.act == Act::page && pages::Press(g_pressed.value, static_cast<float>(x) / g_at.scale, static_cast<float>(y) / g_at.scale)) {
        g_page_drag = true;
        Refresh(window);
      } else if (g_pressed.act == Act::none) {
        g_drag = DragAt(window, x, y);
        GetCursorPos(&g_drag_from);
        GetWindowRect(window, &g_drag_rect);
        if (g_full && !Paged()) SlideControls(window, true);  // a tap, where there is no mouse to move
      }
      return 0;
    case WM_LBUTTONDBLCLK:
      // Two quick clicks on a button are two clicks; anywhere else they are full screen and back.
      if (HotAt(x, y).act == Act::none) SetFull(window, !g_full);
      else SendMessageW(window, WM_LBUTTONDOWN, wparam, lparam);
      return 0;
    case WM_MOUSEMOVE:
      if (g_cap_drag >= 0) DragCap(window, x, false);
      else if (g_page_drag) {
        pages::Drag(static_cast<float>(x) / g_at.scale, static_cast<float>(y) / g_at.scale);
        Refresh(window);
      } else if (g_drag != 0) Dragged(window);
      else MouseMoved(window, x, y);
      return 0;
    case WM_MOUSELEAVE:
      g_hover = {};
      g_mouse_over = g_mouse_awake = false;
      pages::Hover(-1.f, -1.f);
      SlideControls(window, false);
      Refresh(window);
      return 0;
    case WM_LBUTTONUP: {
      const Hot released = HotAt(x, y), pressed = g_pressed;
      const bool moved = g_drag != 0, page_drag = g_page_drag;
      if (g_cap_drag >= 0) DragCap(window, x, true);
      g_pressed = {};
      ReleaseCapture();  // ends the drag too, below
      if (moved) {
        RECT now{};
        GetWindowRect(window, &now);
        SavePlace(window, std::memcmp(&now, &g_drag_rect, sizeof(RECT)) != 0);  // a click alone moves nothing
      }
      if (pressed.act != Act::none && pressed.act != Act::cap && !page_drag && pressed.Same(released)) Clicked(window, pressed);
      return 0;
    }
    case WM_CAPTURECHANGED:
      g_drag = 0;
      g_cap_drag = -1;
      g_page_drag = false;
      return 0;
    case WM_MOUSEWHEEL: {
      // Windows gives the wheel to the window under the mouse, with the focus or without.
      if (!Paged()) return 0;
      POINT at{x, y};
      ScreenToClient(window, &at);
      const float notches = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / static_cast<float>(WHEEL_DELTA);
      if (pages::Wheel(notches, static_cast<float>(at.x) / g_at.scale, static_cast<float>(at.y) / g_at.scale)) Refresh(window);
      return 0;
    }
    case WM_HOTKEY:
      ToggleRecording();
      Refresh(window);
      return 0;
    case WM_KEYDOWN:
      // Only when the window has the focus (Alt+Tab): a click never gives it.
      if (wparam == VK_F11) SetFull(window, !g_full);
      if (wparam == VK_ESCAPE && Paged()) {
        pages::Back();
        PagesChanged(window, true);
      } else if (wparam == VK_ESCAPE) {
        SetFull(window, false);
      }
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
      if (g_drag == 0 && !g_full && !g_placing) SetWindowPos(window, nullptr, to->left, to->top, to->right - to->left, to->bottom - to->top, SWP_NOZORDER | SWP_NOACTIVATE);
      Refresh(window);
      return 0;
    }
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
      // A display changed its size, went or came back, or a taskbar moved. Windows may still be moving windows about: once more when it is done.
      if (message == WM_DISPLAYCHANGE) {
        if (g_drag == 0) FollowDisplays(window);
        SetTimer(window, DISPLAY_TIMER, 1500, nullptr);
      } else if (wparam == SPI_SETWORKAREA && g_full) {
        FollowDisplays(window);
      }
      return 0;
    case WM_SIZE: {
      // Displays can have changed while the window was minimised.
      static bool s_minimised = false;
      if (s_minimised && wparam != SIZE_MINIMIZED) SetTimer(window, DISPLAY_TIMER, 200, nullptr);
      s_minimised = wparam == SIZE_MINIMIZED;
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PRINTCLIENT:
      BitBlt(reinterpret_cast<HDC>(wparam), 0, 0, g.width, g.height, g.dc, 0, 0, SRCCOPY);
      return 0;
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
      StopRecording();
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
  wchar_t name[160] = L"";
  GetPrivateProfileStringW(L"Monitor", L"Display", L"", name, 160, g_ini.c_str());
  g_home = name;
  g_home_rect = saved;
  if (const HMONITOR home = FindDisplay(g_home)) return MoveOnto(home, saved);
  g_away = !g_home.empty();
  // Its monitor may be gone since.
  return MonitorFromRect(&saved, MONITOR_DEFAULTTONULL) != nullptr ? saved : FirstPlace();
}

}  // namespace

void hsf::pages::AddHot(const D2D1_RECT_F& at, int id) { ::AddHot(at, Act::page, link::Set::enabled, id); }
bool hsf::pages::Over(int id) { return Hovered(Act::page, link::Set::enabled, id); }

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const wchar_t *picture = nullptr, *page = L"", *sessions = nullptr;
  int picture_width = 400, picture_height = 0, picture_seconds = 4;
  int count = 0;
  LPWSTR* const args = CommandLineToArgvW(GetCommandLineW(), &count);
  struct ArgsGuard {
    LPWSTR* p;
    ~ArgsGuard() {
      if (p != nullptr) LocalFree(p);
    }
  } args_guard{args};
  for (int i = 1; args != nullptr && i < count; ++i) {
    const auto next = [&] { return i + 1 < count ? args[i + 1] : L""; };
    if (wcscmp(args[i], L"--picture") == 0 && i + 1 < count) picture = args[i + 1];
    if (wcscmp(args[i], L"--width") == 0) picture_width = std::clamp(_wtoi(next()), 100, 8000);
    if (wcscmp(args[i], L"--height") == 0) picture_height = std::clamp(_wtoi(next()), 100, 8000);
    if (wcscmp(args[i], L"--seconds") == 0) picture_seconds = std::clamp(_wtoi(next()), 1, 120);
    if (wcscmp(args[i], L"--page") == 0) page = next();
    if (wcscmp(args[i], L"--sessions") == 0) sessions = next();
    if (wcscmp(args[i], L"--full") == 0) g_full = true;
    if (wcscmp(args[i], L"--more") == 0) g_more = true;
    if (wcscmp(args[i], L"--controls") == 0) g_reveal = 1.f, g_mouse_awake = true;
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
  pages::SetFolder(sessions != nullptr ? sessions : hsf::session::Folder());
  if (picture != nullptr) {
    for (const auto& [name, which] : {std::pair{L"list", pages::Page::list}, {L"report", pages::Page::report}, {L"timeline", pages::Page::timeline}, {L"compare", pages::Page::compare}})
      if (wcscmp(page, name) == 0) pages::Open(which);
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
  if (sessions != nullptr) g_ini = std::wstring(sessions) + L"\\monitor.ini";  // a test keeps off the player's own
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
  else SavePlace(window);
  SetTimer(window, TICK_TIMER, 50, nullptr);
  // For a game that has the mouse. Not when another program has these keys already.
  if (ReadNumber(L"RecordKey", 1) != 0) RegisterHotKey(window, 1, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, VK_F9);
  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  hsf::pc::Stop();
  return 0;
}
