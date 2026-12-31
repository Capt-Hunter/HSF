#include "session_view.h"

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

#include "canvas.h"
#include "session.h"

namespace hsf::pages {
namespace {

using namespace hsf::canvas;
namespace ses = hsf::session;
using ses::Pc;

// What can be clicked: one of these, plus a line's number where there are many.
enum : int { WHOLE = 1, TEN, FIVE, ONE, SECONDS, PREVIOUS, NEXT, CSV, REMOVE, REPORT, TIMELINE, COMPARE, STRIP, GRAPH, ROWS = 1000, TICKS = 100000, HITCHES = 200000 };

struct Loaded {
  std::wstring path;
  ses::Session s;
};

Page g_page = Page::none;
std::wstring g_folder;
std::vector<ses::Entry> g_list;
std::shared_ptr<Loaded> g_open;          // the report and the timeline
std::shared_ptr<Loaded> g_pair[2];       // the two compared; either may be empty
int g_scroll = 0, g_rows_seen = 1;       // the first line of a list on screen, and how many fit
double g_from = 0., g_to = 0.;           // the timeline's part
int g_hitch = -1;                        // the one picked there
float g_mouse_x = -1.f, g_mouse_y = -1.f;
D2D1_RECT_F g_strip{}, g_graph{};        // where the whole session and the lanes were drawn
double g_grab = 0., g_grab_from = 0.;
int g_dragging = 0;
std::wstring g_message;                  // at the bottom for a few seconds
ULONGLONG g_message_until = 0, g_sure_until = 0;

void Say(const std::wstring& text) {
  g_message = text;
  g_message_until = GetTickCount64() + 6000;
}

double Length() { return g_open ? std::max(g_open->s.summary.seconds, 0.001) : 1.; }

std::shared_ptr<Loaded> LoadOne(const std::wstring& path) {
  for (const auto& have : {g_open, g_pair[0], g_pair[1]})
    if (have && have->path == path) return have;
  auto loaded = std::make_shared<Loaded>();
  loaded->path = path;
  if (ses::Load(path, &loaded->s)) return loaded;
  Say(L"THIS SESSION DOES NOT OPEN");
  return nullptr;
}

std::wstring Game(const ses::Head& head) { return Upper(head.game); }

// "TODAY 8:31 PM", "YESTERDAY 10:02 PM", "DEC 9, 9:20 PM".
std::wstring When(const ses::Head& head) {
  const auto local = [](uint64_t time) {
    const FILETIME utc{static_cast<DWORD>(time), static_cast<DWORD>(time >> 32)};
    SYSTEMTIME universal{}, t{};
    FileTimeToSystemTime(&utc, &universal);
    SystemTimeToTzSpecificLocalTime(nullptr, &universal, &t);
    return t;
  };
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  const uint64_t ticks = static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime, day = 24ull * 3600ull * 10000000ull;
  const SYSTEMTIME t = local(head.started);
  const auto same = [&](const SYSTEMTIME& o) { return t.wYear == o.wYear && t.wMonth == o.wMonth && t.wDay == o.wDay; };
  wchar_t clock[32] = L"", date[32] = L"";
  GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, nullptr, clock, 32);
  if (same(local(ticks))) return L"TODAY " + Upper(clock);
  if (same(local(ticks - day))) return L"YESTERDAY " + Upper(clock);
  GetDateFormatEx(L"en-US", 0, &t, t.wYear == local(ticks).wYear ? L"MMM d" : L"MMM d yyyy", date, 32, nullptr);
  return Upper(date) + L", " + Upper(clock);
}

std::wstring Whole(float value) { return value > 0.f ? Format(L"%.0f", value) : std::wstring(L"--"); }
std::wstring Reading(float value, const wchar_t* format) { return value >= 0.f ? Format(format, value) : std::wstring(L"--"); }

// ---- Small parts ----

// A button with its left edge on `x`, or its right edge when `right`. Returns the edge the next one starts from.
float Button(const std::wstring& text, float x, float y, int id, bool lit = false, bool right = false, bool off = false) {
  constexpr float SIZE = 12.5f, HIGH = 20.f, GAP = 5.f;
  const float width = TextWidth(text, SIZE) + 16.f, left = right ? x - width : x;
  const bool over = !off && Over(id);
  Outline({left, y, left + width, y + HIGH}, off ? g_look.line : lit ? g_look.accent : over ? DIM : g_look.border);
  Text(text, left + 8.f, y + HIGH * 0.5f + SIZE * 0.36f, SIZE, off ? g_look.border : lit ? g_look.accent : over ? TEXT : DIM);
  if (!off) AddHot({left, y, left + width, y + HIGH}, id);
  return right ? left - GAP : left + width + GAP;
}

void Panel(const D2D1_RECT_F& at, bool first = false) {
  g.target->FillRectangle(at, Colour(g_look.lane));
  Outline(at, g_look.border);
  if (first) g.target->FillRectangle({at.left, at.top, at.left + 3.f, at.bottom}, Colour(g_look.accent));
}

// The two lines of a scale, at its top and its middle.
void Scale(const D2D1_RECT_F& at, float most) {
  const float middle = (at.top + at.bottom) * 0.5f;
  for (const float y : {at.top, middle}) g.target->DrawLine({at.left, y}, {at.right, y}, Colour(g_look.line), 1.f, g.dots.Get());
  Text(Format(L"%.0f", most), at.left - 6.f, at.top + 4.f, 10.f, DIM, false, At::right);
  Text(Format(L"%.0f", most * 0.5f), at.left - 6.f, middle + 3.5f, 10.f, DIM, false, At::right);
}

void Times(float left, float right, float y, double from, double to, int count) {
  for (int i = 0; i <= count; ++i) {
    const double part = static_cast<double>(i) / count, t = from + (to - from) * part;
    const std::wstring text = to - from < 30. ? Format(L"%d:%04.1f", static_cast<int>(t) / 60, std::fmod(t, 60.)) : ses::Length(t);
    Text(text, left + (right - left) * static_cast<float>(part), y, 11.f, DIM, false, i == 0 ? At::left : i == count ? At::right : At::centre);
  }
}

int Places(const D2D1_RECT_F& at) { return std::clamp(static_cast<int>((at.right - at.left) * 1.5f), 64, 1600); }

void Graph(const std::vector<float>& line, const D2D1_RECT_F& at, uint32_t rgb, float most, float fill) { DrawLoad(line, at, rgb, most, fill, line.size()); }

// A round number at the top of a frame time graph. One long hitch must not flatten the rest.
float Top(float average, float worst) {
  const float need = std::max(average * 2.f, std::min(worst, average * 6.f));
  for (const float most : {4.f, 10.f, 20.f, 30.f, 40.f, 50.f, 100.f, 200.f, 500.f})
    if (most >= need) return most;
  return 1000.f;
}

void Message(float w, float y) {
  if (GetTickCount64() < g_message_until) Text(g_message, w * 0.5f, y, 12.5f, AMBER, false, At::centre);
}

// SAVE CSV and DELETE, from the right edge.
float FileButtons(float right, float y) {
  const bool sure = GetTickCount64() < g_sure_until;
  const float x = Button(sure ? L"CLICK AGAIN TO DELETE" : L"DELETE", right, y, REMOVE, sure, true);
  return Button(L"SAVE CSV", x, y, CSV, false, true);
}

void ClampScroll(int count) { g_scroll = std::clamp(g_scroll, 0, std::max(count - g_rows_seen, 0)); }

// How far down a list is, at its right edge.
void ScrollBar(float x, float top, float end, int count) {
  if (count <= g_rows_seen) return;
  const float high = end - top, part = static_cast<float>(g_rows_seen) / static_cast<float>(count), at = static_cast<float>(g_scroll) / static_cast<float>(count);
  g.target->FillRectangle({x - 3.f, top, x, end}, Colour(g_look.line));
  g.target->FillRectangle({x - 3.f, top + high * at, x, top + high * (at + part)}, Colour(DIM));
}

// ---- The list ----

void DrawEmpty(float w, float top, float h) {
  const std::wstring words = L"NO SESSIONS YET";
  const float y = (top + h) * 0.5f;
  Box(words, (w - Box(words, 0.f, 0.f, 16.f, 0, false)) * 0.5f, y, 16.f, g_look.accent);
  Text(L"PRESS REC WHILE A GAME WITH HSF RUNS", w * 0.5f, y + 26.f, 13.f, DIM, false, At::centre);
}

void DrawList(float w, float h, float top) {
  const float end = h - 34.f, left = PAD, right = w - PAD;
  if (g_list.empty()) return DrawEmpty(w, top, h);
  Panel({left, top, right, end});
  const float unit = (right - left - 24.f) / 900.f;
  const auto x = [&](int column) {
    static constexpr float AT[] = {0.f, 285.f, 440.f, 520.f, 630.f, 700.f, 765.f, 830.f};
    return left + 12.f + AT[column] * unit;
  };
  static const wchar_t* const NAMES[] = {L"GAME", L"DATE", L"LENGTH", L"ENGINE", L"FG FPS", L"BASE", L"1% LOW", L"HITCHES"};
  for (int i = 0; i < 8; ++i) Text(NAMES[i], x(i), top + 20.f, 11.5f, DIM);
  constexpr float ROW = 25.f;
  const float first = top + 28.f;
  const int count = static_cast<int>(g_list.size());
  g_rows_seen = std::max(static_cast<int>((end - first - 4.f) / ROW), 1);
  ClampScroll(count);
  for (int i = g_scroll; i < std::min(g_scroll + g_rows_seen, count); ++i) {
    const ses::Entry& e = g_list[static_cast<size_t>(i)];
    const float y = first + ROW * static_cast<float>(i - g_scroll), base = y + 17.f;
    const D2D1_RECT_F at{left + 4.f, y, right - 8.f, y + ROW};
    Line(left + 12.f, y, right - 12.f, y, g_look.line);
    const bool over = Over(ROWS + i);
    if (over) Outline(at, g_look.accent);
    Text(Game(e.head), x(0), base, 14.f, TEXT, true, At::left, x(1) - x(0) - 12.f);
    const std::wstring values[] = {When(e.head), ses::Length(e.summary.seconds), ses::Made(e.summary), Whole(e.summary.out_fps), Whole(e.summary.base_fps), Whole(e.summary.low_fps)};
    for (int k = 0; k < 6; ++k) Text(values[k], x(k + 1), base, 13.5f, over ? TEXT : DIM);
    Text(Format(L"%u", e.summary.hitches), x(7), base, 13.5f, e.summary.hitches > 0 ? RED : DIM);
    AddHot(at, ROWS + i);
  }
  ScrollBar(right - 3.f, first, end - 4.f, count);
  const uint64_t bytes = std::accumulate(g_list.begin(), g_list.end(), uint64_t{0}, [](uint64_t sum, const ses::Entry& e) { return sum + e.bytes; });
  Text(Format(L"%d SAVED // %.0f MB", count, std::max(static_cast<double>(bytes) / 1048576., 1.)), right, h - 12.f, 12.5f, DIM, false, At::right);
  Button(L"COMPARE TWO", left, h - 27.f, COMPARE, false, false, count < 2);
  Message(w, h - 12.f);
}

// ---- The report ----

// The hitches the report names: the longest that fit, in order of time.
std::vector<int> NamedHitches(const ses::Session& s, int most) {
  std::vector<int> all(s.hitches.size());
  std::iota(all.begin(), all.end(), 0);
  if (static_cast<int>(all.size()) <= most) return all;
  std::stable_sort(all.begin(), all.end(), [&](int a, int b) { return s.hitches[static_cast<size_t>(a)].ms > s.hitches[static_cast<size_t>(b)].ms; });
  all.resize(static_cast<size_t>(std::max(most, 0)));
  std::sort(all.begin(), all.end());
  return all;
}

struct Tile {
  const wchar_t* name;
  std::wstring value;
  const wchar_t* unit = L"";
  uint32_t rgb = TEXT;
};

void DrawReport(float w, float h, float top) {
  if (!g_open) return;
  const ses::Session& s = g_open->s;
  const ses::Summary& sum = s.summary;
  const float left = PAD, right = w - PAD, bottom = h - 34.f;

  std::vector<Tile> tiles;
  if (sum.out_fps > 0.f) tiles.push_back({L"FG FPS", Whole(sum.out_fps)});
  tiles.push_back({L"BASE FPS", Whole(sum.base_fps)});
  tiles.push_back({L"1% LOW", Whole(sum.low_fps)});
  tiles.push_back({L"0.1% LOW", Whole(sum.low01_fps)});
  tiles.push_back({L"99TH FRAME TIME", Format(L"%.1f", sum.p99_ms), L"MS"});
  tiles.push_back({L"HITCHES", Format(L"%u", sum.hitches), L"", sum.hitches > 0 ? RED : TEXT});
  tiles.push_back({L"LENGTH", ses::Length(sum.seconds)});
  const D2D1_RECT_F strip{left, top, right, top + 82.f};
  Panel(strip);
  const float tile = (right - left) / static_cast<float>(tiles.size());
  for (size_t i = 0; i < tiles.size(); ++i) {
    const float x = left + tile * static_cast<float>(i);
    if (i > 0) Line(x, strip.top, x, strip.bottom, g_look.border);
    Text(tiles[i].name, x + 11.f, strip.top + 19.f, 12.f, DIM);
    const float height = sum.seconds >= 3600. && i + 1 == tiles.size() ? 21.f : 27.f;
    const bool clock = tiles[i].value.find(L':') != std::wstring::npos;
    // The segment digits have no colon.
    const float number = clock ? Text(tiles[i].value, x + 11.f, strip.bottom - 12.f, height / 0.7f, tiles[i].rgb, true) : Number(tiles[i].value, x + 11.f, strip.bottom - 12.f, height, tiles[i].rgb);
    Text(tiles[i].unit, x + 15.f + number, strip.bottom - 12.f, 12.5f, DIM);
  }

  const float spare = std::max(bottom - top - 82.f - 14.f, 100.f), graph_end = strip.bottom + 7.f + spare * 0.54f, split = right - 280.f;
  const D2D1_RECT_F frames{left, strip.bottom + 7.f, split - 7.f, graph_end}, list{split, frames.top, right, graph_end};
  Panel(frames, true);
  Panel(list);
  Text(L"FRAME TIME // WHOLE SESSION", frames.left + 13.f, frames.top + 19.f, 13.f, DIM);
  const D2D1_RECT_F at{frames.left + 44.f, frames.top + 42.f, frames.right - 14.f, frames.bottom - 22.f};
  const float most = Top(sum.average_ms, sum.worst_ms);
  Scale(at, most);
  Graph(ses::FrameLine(s, 0., Length(), Places(at)), at, g_look.accent, most, 0.16f);
  Times(at.left, at.right, frames.bottom - 8.f, 0., Length(), 4);
  g_graph = at;

  constexpr float ROW = 21.f;
  const int fits = std::max(static_cast<int>((list.bottom - list.top - 30.f) / ROW), 1);
  const std::vector<int> named = NamedHitches(s, fits);
  const bool part = named.size() < s.hitches.size();
  Text(part ? Format(L"THE %zu LONGEST OF %zu HITCHES", named.size(), s.hitches.size()) : std::wstring(L"HITCHES"), list.left + 11.f, list.top + 19.f, 13.f, DIM);
  if (named.empty()) Text(L"NONE", (list.left + list.right) * 0.5f, (list.top + list.bottom) * 0.5f, 14.f, GREEN, true, At::centre);
  else if (!part) Text(L"CLICK ONE TO SEE IT CLOSE UP", list.right - 10.f, list.top + 19.f, 10.5f, DIM, false, At::right);
  for (size_t i = 0; i < named.size(); ++i) {
    const ses::Hitch& hitch = s.hitches[static_cast<size_t>(named[i])];
    const int id = HITCHES + named[i];
    const bool over = Over(id);
    const float y = list.top + 28.f + ROW * static_cast<float>(i), base = y + 15.f;
    const D2D1_RECT_F row{list.left + 4.f, y, list.right - 4.f, y + ROW};
    if (over) Outline(row, g_look.accent);
    Text(Format(L"%zu", i + 1), list.left + 12.f, base, 12.5f, DIM);
    Text(ses::Length(hitch.at), list.left + 34.f, base, 12.5f, TEXT);
    Text(Format(L"%.0f MS", hitch.ms), list.left + 88.f, base, 12.5f, RED, true);
    Text(hitch.gpu_load >= 0.f ? Format(L"GPU %.0f %%", hitch.gpu_load) : L"", list.left + 148.f, base, 12.5f, TEXT);
    Text(hitch.cpu_load >= 0.f ? Format(L"CPU %.0f %%", hitch.cpu_load) : L"", list.left + 211.f, base, 12.5f, TEXT);
    AddHot(row, id);
    // Its number over its peak in the graph.
    const float x = at.left + static_cast<float>(hitch.at / Length()) * (at.right - at.left), peak = at.bottom - std::min(hitch.ms / most, 1.f) * (at.bottom - at.top) - 9.f;
    const D2D1_ELLIPSE ring{{x, peak}, 7.f, 7.f};
    g.target->FillEllipse(ring, Colour(over ? RED : g_look.panel));
    g.target->DrawEllipse(ring, Colour(RED), 1.f);
    Text(Format(L"%zu", i + 1), x, peak + 3.5f, 10.f, over ? g_look.panel : RED, true, At::centre);
    AddHot({x - 8.f, peak - 8.f, x + 8.f, at.bottom}, id);
  }

  struct Load {
    const wchar_t* name;
    float Pc::*field;
    float Pc::*of;
    std::wstring upper, lower;
  };
  const double end = Length();
  const auto average = [&](float Pc::*field) { return ses::PcAverage(s, field, 0., end); };
  const std::wstring degrees = L"%.0f \x00B0""C";
  const Load loads[] = {{L"GPU", &Pc::gpu_load, nullptr, Reading(average(&Pc::gpu_temp), degrees.c_str()), Reading(average(&Pc::gpu_watts), L"%.0f W")},
                        {L"CPU", &Pc::cpu_load, nullptr, Reading(average(&Pc::cpu_temp), degrees.c_str()), Reading(average(&Pc::cpu_watts), L"%.0f W")},
                        {L"VRAM", &Pc::vram_used, &Pc::vram_total, Reading(average(&Pc::vram_used), L"%.1f GB"), Reading(average(&Pc::vram_total), L"OF %.0f GB")},
                        {L"RAM", &Pc::ram_used, &Pc::ram_total, Reading(average(&Pc::ram_used), L"%.1f GB"), Reading(average(&Pc::ram_total), L"OF %.0f GB")}};
  const float wide = (right - left - 21.f) / 4.f;
  for (int i = 0; i < 4; ++i) {
    const Load& load = loads[i];
    const float x = left + (wide + 7.f) * static_cast<float>(i);
    const D2D1_RECT_F panel{x, graph_end + 7.f, x + wide, bottom};
    Panel(panel);
    Text(load.name, x + 11.f, panel.top + 18.f, 13.f, DIM);
    const float base = panel.top + 44.f, number = Number(Reading(ses::PcAverage(s, load.field, 0., end, load.of), L"%.0f"), x + 11.f, base, 18.f, TEXT);
    Text(L"%", x + 15.f + number, base, 12.5f, DIM);
    // A reading this PC does not have is left out.
    if (load.upper != L"--") Text(load.upper, panel.right - 11.f, base - 14.f, 12.5f, TEXT, false, At::right);
    if (load.lower != L"--") Text(load.lower, panel.right - 11.f, base, 12.5f, DIM, false, At::right);
    const D2D1_RECT_F graph{x + 11.f, panel.top + 54.f, panel.right - 11.f, panel.bottom - 10.f};
    Graph(ses::PcLine(s, load.field, 0., end, Places(graph), load.of), graph, TEXT, 100.f, 0.1f);
  }
  const float x = Button(L"OPEN TIMELINE", left, h - 27.f, TIMELINE);
  Button(L"COMPARE WITH...", x, h - 27.f, COMPARE, false, false, g_list.size() < 2);
  FileButtons(right, h - 27.f);
  if (sum.lost > 0 && GetTickCount64() >= g_message_until)
    Text(Format(L"%llu FRAMES WERE MISSED WHILE RECORDING", static_cast<unsigned long long>(sum.lost)), w * 0.5f, h - 12.f, 12.5f, AMBER, false, At::centre);
  Message(w, h - 12.f);
}

// ---- The timeline ----

constexpr double LEAST_SPAN = 2.;

void SetSpan(double from, double to) {
  const double span = std::clamp(to - from, std::min(LEAST_SPAN, Length()), Length());
  g_from = std::clamp(from, 0., Length() - span);
  g_to = g_from + span;
}

void Around(double at, double span) { SetSpan(at - span * 0.5, at + span * 0.5); }

void PickHitch(int index, double span) {
  if (!g_open || g_open->s.hitches.empty()) return;
  g_hitch = std::clamp(index, 0, static_cast<int>(g_open->s.hitches.size()) - 1);
  Around(g_open->s.hitches[static_cast<size_t>(g_hitch)].at, span);
}

void DrawTimelinePage(float w, float h, float top) {
  if (!g_open) return;
  const ses::Session& s = g_open->s;
  const float left = PAD, right = w - PAD, bottom = h - 34.f;
  // The whole session, and the part shown below.
  const D2D1_RECT_F strip{left, top, right, top + 38.f};
  Panel(strip);
  Text(L"WHOLE SESSION", left + 11.f, top + 23.f, 12.f, DIM);
  Text(ses::Length(Length()), right - 11.f, top + 23.f, 12.f, DIM, false, At::right);
  g_strip = {left + 126.f, top + 4.f, right - 76.f, strip.bottom - 4.f};
  const float strip_top = Top(s.summary.average_ms, s.summary.worst_ms);
  Graph(ses::FrameLine(s, 0., Length(), Places(g_strip)), g_strip, DIM, strip_top, 0.1f);
  const auto on_strip = [&](double t) { return g_strip.left + static_cast<float>(t / Length()) * (g_strip.right - g_strip.left); };
  const float a = on_strip(g_from), b = std::max(on_strip(g_to), a + 2.f);
  g.target->FillRectangle({a, top + 1.f, b, strip.bottom - 1.f}, Colour(g_look.accent, 0.16f));
  for (const float x : {a, b}) Line(x, top, x, strip.bottom, g_look.accent, 1.6f);
  AddHot({g_strip.left - 8.f, top, g_strip.right + 8.f, strip.bottom}, STRIP);

  // Five lanes over the same time.
  constexpr float GAP = 5.f, DETAIL = 74.f;
  const float lanes_top = strip.bottom + 7.f, axis = bottom - 16.f, high = (axis - lanes_top - GAP * 4.f) / 5.f;
  g_graph = {left + 134.f, lanes_top, right - DETAIL * 3.f - 12.f, axis};
  const int places = Places(g_graph);
  const ses::Span span = ses::FrameSpan(s, g_from, g_to);
  const auto average = [&](float Pc::*field) { return ses::PcAverage(s, field, g_from, g_to); };
  // With the mouse on the graphs the big numbers are those of that moment.
  const bool hover = g_mouse_x >= g_graph.left && g_mouse_x < g_graph.right && g_mouse_y >= lanes_top && g_mouse_y < axis && g_dragging == 0;
  const float part = hover ? (g_mouse_x - g_graph.left) / (g_graph.right - g_graph.left) : 0.f;

  struct Detail {
    const wchar_t* name;
    std::wstring value;
    uint32_t rgb = TEXT;
  };
  struct Lane {
    const wchar_t* name;
    const wchar_t* unit;
    std::vector<float> line;
    float value, most;
    std::vector<Detail> details;
  };
  const std::wstring degrees = L"%.0f \x00B0""C";
  const float frame_top = span.frames > 0 ? Top(span.average_ms, span.worst_ms) : strip_top;
  Lane lanes[] = {
      {L"FRAME TIME", L"MS", ses::FrameLine(s, g_from, g_to, places), span.average_ms > 0.f ? span.average_ms : ses::NONE, frame_top,
       {{L"AVERAGE", Format(L"%.1f MS", span.average_ms)}, {L"99TH", Format(L"%.1f MS", span.p99_ms)}, {L"HITCHES", Format(L"%d", span.hitches), span.hitches > 0 ? RED : TEXT}}},
      {L"GPU", L"%", ses::PcLine(s, &Pc::gpu_load, g_from, g_to, places), average(&Pc::gpu_load), 100.f,
       {{L"TEMP", Reading(average(&Pc::gpu_temp), degrees.c_str())}, {L"CLOCK", Reading(average(&Pc::gpu_mhz), L"%.0f MHZ")}, {L"POWER", Reading(average(&Pc::gpu_watts), L"%.0f W")}}},
      {L"CPU", L"%", ses::PcLine(s, &Pc::cpu_load, g_from, g_to, places), average(&Pc::cpu_load), 100.f,
       {{L"TEMP", Reading(average(&Pc::cpu_temp), degrees.c_str())}, {L"TOP CORE", Reading(average(&Pc::cpu_top), L"%.0f %%")}, {L"POWER", Reading(average(&Pc::cpu_watts), L"%.0f W")}}},
      {L"VRAM", L"%", ses::PcLine(s, &Pc::vram_used, g_from, g_to, places, &Pc::vram_total), ses::PcAverage(s, &Pc::vram_used, g_from, g_to, &Pc::vram_total), 100.f,
       {{L"MOST USED", Reading(ses::PcMost(s, &Pc::vram_used, g_from, g_to), L"%.1f GB")}, {L"TOTAL", Reading(average(&Pc::vram_total), L"%.0f GB")}}},
      {L"RAM", L"%", ses::PcLine(s, &Pc::ram_used, g_from, g_to, places, &Pc::ram_total), ses::PcAverage(s, &Pc::ram_used, g_from, g_to, &Pc::ram_total), 100.f,
       {{L"MOST USED", Reading(ses::PcMost(s, &Pc::ram_used, g_from, g_to), L"%.1f GB")}, {L"TOTAL", Reading(average(&Pc::ram_total), L"%.0f GB")}}}};
  for (int i = 0; i < 5; ++i) {
    Lane& lane = lanes[i];
    const bool first = i == 0;
    const float y = lanes_top + (high + GAP) * static_cast<float>(i), middle = y + high * 0.5f;
    Panel({left, y, right, y + high}, first);
    const D2D1_RECT_F graph{g_graph.left, y + 7.f, g_graph.right, y + high - 7.f};
    Scale(graph, lane.most);
    Graph(lane.line, graph, first ? g_look.accent : TEXT, lane.most, first ? 0.16f : 0.09f);
    Text(lane.name, left + 13.f, middle - 9.f, 13.f, DIM, true);
    const float value = hover ? lane.line[std::min(static_cast<size_t>(part * static_cast<float>(lane.line.size())), lane.line.size() - 1)] : lane.value;
    const float number = Number(Reading(value, first ? L"%.1f" : L"%.0f"), left + 13.f, middle + 19.f, 21.f, hover ? g_look.accent : TEXT);
    Text(lane.unit, left + 18.f + number, middle + 19.f, 12.5f, DIM);
    float x = g_graph.right + 16.f;
    for (const Detail& detail : lane.details) {
      if (detail.value == L"--") continue;  // a reading this PC does not have
      Text(detail.name, x, middle - 5.f, 11.f, DIM);
      Text(detail.value, x, middle + 12.f, 15.f, detail.rgb, true);
      x += DETAIL;
    }
  }
  Times(g_graph.left, g_graph.right, bottom - 3.f, g_from, g_to, 5);

  const auto on_graph = [&](double t) { return g_graph.left + static_cast<float>((t - g_from) / (g_to - g_from)) * (g_graph.right - g_graph.left); };
  // The longest hitches marked through all lanes; the picked one, else the longest, with its length.
  std::vector<int> marked;
  for (int i = 0; i < static_cast<int>(s.hitches.size()); ++i)
    if (const double t = s.hitches[static_cast<size_t>(i)].at; t >= g_from && t <= g_to) marked.push_back(i);
  std::stable_sort(marked.begin(), marked.end(), [&](int x, int y) { return s.hitches[static_cast<size_t>(x)].ms > s.hitches[static_cast<size_t>(y)].ms; });
  const bool picked = std::find(marked.begin(), marked.end(), g_hitch) != marked.end();
  const int named = picked ? g_hitch : marked.empty() ? -1 : marked[0];
  if (marked.size() > 12) marked.resize(12);
  for (const int i : marked)
    if (i != named) g.target->DrawLine({on_graph(s.hitches[static_cast<size_t>(i)].at), lanes_top}, {on_graph(s.hitches[static_cast<size_t>(i)].at), axis}, Colour(RED, 0.5f), 1.f, g.dots.Get());
  if (named >= 0) {
    const ses::Hitch& hitch = s.hitches[static_cast<size_t>(named)];
    const float x = on_graph(hitch.at);
    g.target->DrawLine({x, lanes_top}, {x, axis}, Colour(RED), 1.2f, g.dots.Get());
    const std::wstring words = Format(L"HITCH %.0f MS // ", hitch.ms) + ses::Length(hitch.at);
    const float width = TextWidth(words, 12.f, true) + 12.f, from = x - width - 5.f < g_graph.left ? x + 5.f : x - width - 5.f;
    g.target->FillRectangle({from, lanes_top + 6.f, from + width, lanes_top + 24.f}, Colour(g_look.panel));
    Outline({from, lanes_top + 6.f, from + width, lanes_top + 24.f}, RED);
    Text(words, from + 6.f, lanes_top + 19.f, 12.f, RED, true);
  }
  if (hover) {
    Line(g_mouse_x, lanes_top, g_mouse_x, axis, TEXT, 1.f, 0.5f);
    const double t = g_from + (g_to - g_from) * part;
    const std::wstring words = Format(L"%d:%05.2f", static_cast<int>(t) / 60, std::fmod(t, 60.));
    const float half = TextWidth(words, 11.f, true) * 0.5f + 5.f, x = std::clamp(g_mouse_x, g_graph.left + half, g_graph.right - half);
    g.target->FillRectangle({x - half, axis + 1.f, x + half, bottom}, Colour(g_look.panel));
    Text(words, x, bottom - 3.f, 11.f, g_look.accent, true, At::centre);
  }
  AddHot(g_graph, GRAPH);

  const double shown = g_to - g_from;
  const auto is = [&](double span_wanted) { return std::fabs(shown - span_wanted) < 0.01 && Length() > span_wanted; };
  const float y = h - 27.f;
  float x = Button(L"REPORT", left, y, REPORT) + 10.f;
  x = Button(L"WHOLE", x, y, WHOLE, shown >= Length() - 0.01);
  x = Button(L"10 MIN", x, y, TEN, is(600.), false, Length() <= 600.);
  x = Button(L"5 MIN", x, y, FIVE, is(300.), false, Length() <= 300.);
  x = Button(L"1 MIN", x, y, ONE, is(60.), false, Length() <= 60.);
  x = Button(L"10 S", x, y, SECONDS, is(10.), false, Length() <= 10.);
  Text(L"WHEEL ZOOMS // DRAG MOVES", x + 8.f, y + 14.5f, 11.f, g_look.border);
  x = FileButtons(right, y);
  x = Button(L"HITCH >", x, y, NEXT, false, true, s.hitches.empty());
  Button(L"< HITCH", x, y, PREVIOUS, false, true, s.hitches.empty());
  Message(w, h - 12.f);
}

// ---- Two compared ----

// The second session's colour: one that stands apart from the accent.
uint32_t Second() { return g_look.accent == 0x3CC8FF ? 0xFFB428 : 0x5FB4FF; }

void DrawCompare(float w, float h, float top) {
  const float left = PAD, right = w - PAD, bottom = h - 12.f, split = left + 240.f;
  const uint32_t rgb[2] = {g_look.accent, Second()};
  // The list, with a box to tick on each.
  const D2D1_RECT_F side{left, top, split, bottom};
  Panel(side);
  Text(L"TICK TWO TO COMPARE", left + 10.f, top + 18.f, 11.5f, DIM);
  constexpr float ROW = 69.f;
  const float first = top + 27.f;
  const int count = static_cast<int>(g_list.size());
  g_rows_seen = std::max(static_cast<int>((bottom - first) / ROW), 1);
  ClampScroll(count);
  Text(Format(L"%d SAVED", count), split - 10.f, top + 18.f, 11.5f, DIM, false, At::right);
  for (int i = g_scroll; i < std::min(g_scroll + g_rows_seen, count); ++i) {
    const ses::Entry& e = g_list[static_cast<size_t>(i)];
    const int which = g_pair[0] && g_pair[0]->path == e.path ? 0 : g_pair[1] && g_pair[1]->path == e.path ? 1 : -1;
    const float y = first + ROW * static_cast<float>(i - g_scroll);
    const D2D1_RECT_F at{left + 7.f, y, split - 9.f, y + ROW - 6.f};
    Outline(at, which >= 0 ? rgb[which] : Over(TICKS + i) ? DIM : g_look.border);
    const D2D1_RECT_F box{at.left + 9.f, y + 9.f, at.left + 21.f, y + 21.f};
    if (which >= 0) {
      g.target->FillRectangle(box, Colour(rgb[which]));
      Line(box.left + 2.5f, box.top + 6.f, box.left + 5.f, box.top + 9.f, g_look.panel, 1.6f);
      Line(box.left + 5.f, box.top + 9.f, box.left + 9.5f, box.top + 3.f, g_look.panel, 1.6f);
    } else {
      Outline(box, DIM);
    }
    const float x = at.left + 29.f, room = at.right - x - 6.f;
    Text(Game(e.head), x, y + 20.f, 13.5f, TEXT, true, At::left, room);
    Text(When(e.head) + L" // " + ses::Length(e.summary.seconds), x, y + 37.f, 11.5f, DIM, false, At::left, room);
    Text(ses::Made(e.summary) + L" // " + Whole(e.summary.base_fps) + L" FPS // " + ses::Hitches(e.summary.hitches), x, y + 53.f, 11.5f, DIM, false, At::left, room);
    AddHot(at, TICKS + i);
  }
  ScrollBar(split - 3.f, first, bottom - 6.f, count);

  const float from = split + 7.f;
  if (!g_pair[0] && !g_pair[1]) {
    Panel({from, top, right, bottom});
    Text(L"TICK TWO SESSIONS ON THE LEFT", (from + right) * 0.5f, (top + bottom) * 0.5f, 14.f, DIM, false, At::centre);
    Message(w, h - 18.f);
    return;
  }
  // The numbers side by side, and what the first has over the second.
  const ses::Summary* const a = g_pair[0] ? &g_pair[0]->s.summary : nullptr;
  const ses::Summary* const b = g_pair[1] ? &g_pair[1]->s.summary : nullptr;
  const D2D1_RECT_F table{from, top, right, top + 142.f};
  Panel(table);
  const float unit = (right - from) / 670.f;
  const float columns[] = {from + 190.f * unit, from + 350.f * unit, from + 520.f * unit};
  const bool same_game = a != nullptr && b != nullptr && wcscmp(g_pair[0]->s.head.game, g_pair[1]->s.head.game) == 0;
  Text(same_game ? Game(g_pair[0]->s.head) : L"", from + 11.f, top + 19.f, 13.f, DIM, false, At::left, 170.f * unit);
  for (int i = 0; i < 2; ++i) {
    if (!g_pair[i]) {
      Text(L"TICK ONE MORE", columns[i], top + 19.f, 13.f, DIM);
      continue;
    }
    // Named by what is different: the game, the engine, or the time.
    const bool same_made = a != nullptr && b != nullptr && ses::Made(*a) == ses::Made(*b);
    const ses::Session& s = g_pair[i]->s;
    Text(!same_game && a != nullptr && b != nullptr ? Game(s.head) : same_made ? When(s.head) : ses::Made(s.summary), columns[i], top + 19.f, 13.f, rgb[i], true, At::left, 150.f * unit);
  }
  Text(L"DIFFERENCE", columns[2], top + 19.f, 13.f, DIM, true);
  const auto per_hour = [](const ses::Summary& s) { return s.seconds > 0. ? static_cast<float>(s.hitches / s.seconds * 3600.) : 0.f; };
  struct Row {
    const wchar_t* name;
    float value[2];
    bool more_is_better;
  };
  const auto both = [&](auto get) { return std::pair<float, float>{a != nullptr ? get(*a) : ses::NONE, b != nullptr ? get(*b) : ses::NONE}; };
  const auto [out0, out1] = both([](const ses::Summary& s) { return s.out_fps; });
  const auto [base0, base1] = both([](const ses::Summary& s) { return s.base_fps; });
  const auto [low0, low1] = both([](const ses::Summary& s) { return s.low_fps; });
  const auto [lows0, lows1] = both([](const ses::Summary& s) { return s.low01_fps; });
  const auto [hitch0, hitch1] = both(per_hour);
  const Row rows[] = {{L"FG FPS", {out0, out1}, true}, {L"BASE FPS", {base0, base1}, true}, {L"1% LOW", {low0, low1}, true}, {L"0.1% LOW", {lows0, lows1}, true}, {L"HITCHES PER HOUR", {hitch0, hitch1}, false}};
  for (int i = 0; i < 5; ++i) {
    const Row& row = rows[i];
    const float y = top + 28.f + 22.f * static_cast<float>(i), base = y + 16.f;
    Line(from + 11.f, y, right - 11.f, y, g_look.line);
    Text(row.name, from + 11.f, base, 13.f, DIM);
    for (int k = 0; k < 2; ++k)
      if (g_pair[k]) Text(Reading(row.value[k], L"%.0f"), columns[k], base, 15.f, TEXT, true);
    if (!std::isfinite(row.value[0]) || !std::isfinite(row.value[1]) || row.value[0] < 0.f || row.value[1] < 0.f) continue;
    // Of the rounded numbers, so it is what the two beside it say.
    const double diff = std::clamp(std::round(static_cast<double>(row.value[0])) - std::round(static_cast<double>(row.value[1])),
                                   static_cast<double>((std::numeric_limits<int>::min)()), static_cast<double>((std::numeric_limits<int>::max)()));
    const int difference = static_cast<int>(diff);
    Text(difference == 0 ? std::wstring(L"0") : Format(L"%+d", difference), columns[2], base, 15.f, difference == 0 ? DIM : (difference > 0) == row.more_is_better ? GREEN : RED, true);
  }

  const double end = std::max(a != nullptr ? a->seconds : 0., b != nullptr ? b->seconds : 0.);
  const float room = bottom - table.bottom - 14.f, frames_end = table.bottom + 7.f + room * 0.54f;
  const D2D1_RECT_F frames{from, table.bottom + 7.f, right, frames_end}, at{from + 44.f, frames.top + 30.f, right - 14.f, frames_end - 22.f};
  Panel(frames);
  Text(L"FRAME TIME", from + 11.f, frames.top + 19.f, 13.f, DIM);
  float most = 4.f;
  for (const ses::Summary* const s : {a, b})
    if (s != nullptr) most = std::max(most, Top(s->average_ms, s->worst_ms));
  Scale(at, most);
  Times(at.left, at.right, frames_end - 8.f, 0., end, 4);
  // Both from their own start, on one scale of time: the shorter one ends earlier.
  for (int i = 1; i >= 0; --i)
    if (g_pair[i]) Graph(ses::FrameLine(g_pair[i]->s, 0., end, Places(at)), at, rgb[i], most, 0.f);

  struct Chart {
    const wchar_t* name;
    float Pc::*field;
    const wchar_t* format;
    bool load;
  };
  const Chart charts[] = {{L"GPU", &Pc::gpu_load, L"%.0f %%", true}, {L"CPU", &Pc::cpu_load, L"%.0f %%", true}, {L"GPU POWER", &Pc::gpu_watts, L"%.0f W", false}};
  const float wide = (right - from - 14.f) / 3.f;
  for (int i = 0; i < 3; ++i) {
    const float x = from + (wide + 7.f) * static_cast<float>(i);
    const D2D1_RECT_F panel{x, frames_end + 7.f, x + wide, bottom}, graph{x + 11.f, panel.top + 30.f, panel.right - 11.f, bottom - 10.f};
    Panel(panel);
    Text(charts[i].name, x + 11.f, panel.top + 19.f, 13.f, DIM);
    float top_value = 100.f;
    if (!charts[i].load) {
      for (const auto& one : g_pair)
        if (one) top_value = std::max(top_value, ses::PcMost(one->s, charts[i].field, 0., end) * 1.1f);
    }
    for (int k = 1; k >= 0; --k) {
      if (!g_pair[k]) continue;
      Text(Reading(ses::PcAverage(g_pair[k]->s, charts[i].field, 0., end), charts[i].format), panel.right - 11.f - (k == 0 ? 54.f : 0.f), panel.top + 19.f, 13.f, rgb[k], true, At::right);
      Graph(ses::PcLine(g_pair[k]->s, charts[i].field, 0., end, Places(graph)), graph, rgb[k], top_value, 0.f);
    }
  }
}

void SaveCsv() {
  if (!g_open) return;
  PWSTR documents = nullptr;
  std::wstring folder;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents))) folder = std::wstring(documents) + L"\\HSF";
  CoTaskMemFree(documents);
  if (folder.empty()) return;
  CreateDirectoryW(folder.c_str(), nullptr);
  const size_t slash = g_open->path.find_last_of(L'\\'), dot = g_open->path.find_last_of(L'.');
  const size_t start = slash == std::wstring::npos ? 0 : slash + 1;
  const size_t count = (dot == std::wstring::npos || dot <= start) ? std::wstring::npos : dot - start;
  const std::wstring name = g_open->path.substr(start, count) + L".csv";
  Say(ses::SaveCsv(g_open->s, folder + L"\\" + name) ? L"SAVED IN DOCUMENTS\\HSF" : L"COULD NOT WRITE TO DOCUMENTS\\HSF");
}

void RemoveOpen() {
  if (!g_open) return;
  if (GetTickCount64() >= g_sure_until) {
    g_sure_until = GetTickCount64() + 4000;
    return;
  }
  g_sure_until = 0;
  if (Delete(g_open->path)) {
    g_page = Page::list;
    Say(L"MOVED TO THE RECYCLE BIN");
  } else {
    Say(L"COULD NOT DELETE IT");
  }
}

void TickOne(int index) {
  if (index < 0 || index >= static_cast<int>(g_list.size())) return;
  const std::wstring& path = g_list[static_cast<size_t>(index)].path;
  for (auto& one : g_pair)
    if (one && one->path == path) {
      one = nullptr;
      return;
    }
  // Into the free place; with both taken it takes the second's.
  (!g_pair[0] ? g_pair[0] : g_pair[1]) = LoadOne(path);
}

}  // namespace

void SetFolder(const std::wstring& folder) { g_folder = folder; }
const std::wstring& Folder() { return g_folder; }
Page Shown() { return g_page; }

void Reload() {
  g_list = g_folder.empty() ? std::vector<ses::Entry>() : ses::List(g_folder);
}

void Open(Page page) {
  g_page = page;
  if (page == Page::none) {
    g_open = g_pair[0] = g_pair[1] = nullptr;  // a long session takes some memory
    g_list.clear();
    g_sure_until = 0;
    return;
  }
  Reload();
  g_scroll = 0;
  g_message_until = g_sure_until = 0;
  // For pictures of the pages: the newest sessions.
  if ((page == Page::report || page == Page::timeline) && !g_open && !g_list.empty()) OpenSession(g_list[0].path);
  if (page == Page::timeline && g_open) {
    const auto& hitches = g_open->s.hitches;
    const auto longest = std::max_element(hitches.begin(), hitches.end(), [](const ses::Hitch& a, const ses::Hitch& b) { return a.ms < b.ms; });
    SetSpan(0., Length());
    if (longest != hitches.end()) PickHitch(static_cast<int>(longest - hitches.begin()), 300.);
    g_page = page;
  }
  if (page == Page::compare && !g_pair[0] && g_list.size() > 2) {
    TickOne(1);
    TickOne(2);
  }
}

void OpenSession(const std::wstring& path) {
  if (g_list.empty()) Reload();
  g_open = LoadOne(path);
  g_page = g_open ? Page::report : Page::list;
  g_hitch = -1;
  g_sure_until = 0;
}

void Back() {
  g_sure_until = 0;
  if (g_page == Page::list) return Open(Page::none);
  g_page = g_page == Page::timeline ? Page::report : Page::list;
}

std::wstring Title() {
  if (g_page == Page::list) return L"RECORDED SESSIONS";
  if (g_page == Page::compare) return g_pair[0] && g_pair[1] ? L"COMPARING TWO SESSIONS" : L"COMPARE";
  if (!g_open) return L"";
  const ses::Session& s = g_open->s;
  return Game(s.head) + L" // " + When(s.head) + L" // " + ses::Length(s.summary.seconds) + L" // " + ses::Made(s.summary);
}

void Draw(float w, float h, float top) {
  if (g_page == Page::list) DrawList(w, h, top);
  if (g_page == Page::report) DrawReport(w, h, top);
  if (g_page == Page::timeline) DrawTimelinePage(w, h, top);
  if (g_page == Page::compare) DrawCompare(w, h, top);
}

void Click(int id) {
  if (id != REMOVE) g_sure_until = 0;
  if (id >= HITCHES) {
    g_page = Page::timeline;
    PickHitch(id - HITCHES, std::min(60., Length()));
    return;
  }
  if (id >= TICKS) return TickOne(id - TICKS);
  if (id >= ROWS) {
    if (const size_t i = static_cast<size_t>(id - ROWS); i < g_list.size()) OpenSession(g_list[i].path);
    return;
  }
  const double middle = (g_from + g_to) * 0.5;
  switch (id) {
    case WHOLE: return SetSpan(0., Length());
    case TEN: return Around(middle, 600.);
    case FIVE: return Around(middle, 300.);
    case ONE: return Around(middle, 60.);
    case SECONDS: return Around(middle, 10.);
    case PREVIOUS:
    case NEXT: {
      if (!g_open) return;
      // From the picked one, else from the middle of what is shown. A whole session closes in on it.
      const auto& hitches = g_open->s.hitches;
      int to = g_hitch + (id == NEXT ? 1 : -1);
      if (g_hitch < 0) {
        const auto after = std::find_if(hitches.begin(), hitches.end(), [&](const ses::Hitch& hitch) { return hitch.at > middle; });
        to = static_cast<int>(after - hitches.begin()) - (id == NEXT ? 0 : 1);
      }
      return PickHitch(to, std::min(g_to - g_from, std::min(300., Length())));
    }
    case CSV: return SaveCsv();
    case REMOVE: return RemoveOpen();
    case REPORT: return Back();
    case TIMELINE:
      if (!g_open) return;
      g_page = Page::timeline;
      g_hitch = -1;
      return SetSpan(0., Length());
    case COMPARE:
      g_pair[0] = g_page == Page::report ? g_open : nullptr;
      g_pair[1] = nullptr;
      g_page = Page::compare;
      g_scroll = 0;
      return;
    default: return;
  }
}

bool Press(int id, float x, float y) {
  if (id != STRIP && id != GRAPH) return false;
  g_dragging = id;
  if (id == STRIP && g_strip.right > g_strip.left) {
    // On the part shown it moves from there, elsewhere it comes to the mouse first.
    const double at = static_cast<double>((x - g_strip.left) / (g_strip.right - g_strip.left)) * Length();
    if (at < g_from || at > g_to) Around(at, g_to - g_from);
  }
  g_grab = x;
  g_grab_from = g_from;
  Drag(x, y);
  return true;
}

void Drag(float x, float) {
  const double span = g_to - g_from, moved = x - g_grab;
  const double width = g_dragging == STRIP ? (g_strip.right - g_strip.left) : (g_graph.right - g_graph.left);
  if (width <= 0.) return;
  const double from = g_dragging == STRIP ? g_grab_from + moved / width * Length() : g_grab_from - moved / width * span;
  SetSpan(from, from + span);
}

bool Hover(float x, float y) {
  g_dragging = 0;
  if (x == g_mouse_x && y == g_mouse_y) return false;
  const bool was = g_mouse_x >= g_graph.left && g_mouse_x < g_graph.right && g_mouse_y >= g_graph.top && g_mouse_y < g_graph.bottom;
  g_mouse_x = x;
  g_mouse_y = y;
  const bool is = x >= g_graph.left && x < g_graph.right && y >= g_graph.top && y < g_graph.bottom;
  return g_page == Page::timeline && (was || is);
}

bool Wheel(float notches, float x, float y) {
  if (g_page == Page::list || g_page == Page::compare) {
    const int before = g_scroll;
    const float delta = std::isfinite(notches) ? std::clamp(std::round(notches), -1000.f, 1000.f) : 0.f;
    g_scroll -= static_cast<int>(delta);
    ClampScroll(static_cast<int>(g_list.size()));
    return g_scroll != before;
  }
  if (g_page != Page::timeline || y < g_strip.top || g_graph.right <= g_graph.left || !std::isfinite(notches)) return false;
  // Around the moment under the mouse.
  const double part = std::clamp(static_cast<double>((x - g_graph.left) / (g_graph.right - g_graph.left)), 0., 1.), at = g_from + (g_to - g_from) * part;
  const double span = std::clamp((g_to - g_from) * std::pow(0.8, static_cast<double>(notches)), std::min(LEAST_SPAN, Length()), Length());
  SetSpan(at - span * part, at + span * (1. - part));
  return true;
}

bool Tick() {
  static bool s_message = false, s_sure = false;
  const ULONGLONG now = GetTickCount64();
  const bool message = now < g_message_until, sure = now < g_sure_until;
  const bool changed = message != s_message || sure != s_sure;
  s_message = message;
  s_sure = sure;
  return changed;
}

bool Delete(const std::wstring& path) {
  std::wstring list = path;
  list.push_back(L'\0');  // the list of files ends with two
  SHFILEOPSTRUCTW move{};
  move.wFunc = FO_DELETE;
  move.pFrom = list.c_str();
  move.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
  if (SHFileOperationW(&move) != 0 || move.fAnyOperationsAborted) return false;
  for (auto* const one : {&g_open, &g_pair[0], &g_pair[1]})
    if (*one && (*one)->path == path) *one = nullptr;
  if (g_page != Page::none) Reload();
  return true;
}

}  // namespace hsf::pages
