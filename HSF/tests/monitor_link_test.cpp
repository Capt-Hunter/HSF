// Offline test of what HSF tells HSF Monitor (src/monitor_link.h): whole copies while the other side writes, several games at once, and a game
// that goes away. No game or GPU needed (build\<arch>\monitor_link_test.exe).
// "monitor_link_test.exe feed <state> <seconds>" instead plays a game with made-up numbers, to look at HSF Monitor without one.
// States: on, off, waiting, problem, hitch, two, long, old (an HSF without settings). It takes the settings clicked in HSF Monitor, as HSF does.
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "../src/monitor_link.h"

using namespace hsf::monitor;

namespace {

int g_failed = 0;
void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failed;
}

// The block of this process's game `pid`, whatever its number (a real game may hold some of the names).
bool Find(uint32_t pid, Stats* out) {
  for (int i = 0; i < MAX_GAMES; ++i)
    if (Read(i, out) && out->pid == pid) return true;
  return false;
}

// The made-up game's settings, changed by clicks in HSF Monitor.
Stats g_set = [] {
  Stats s;
  s.enabled = 1;
  s.multiplier_pick = 3;
  s.reflex_pick = 1;
  s.overlay_pick = 1;
  s.panel_rgb = COLOURS[0][0];
  s.accent_rgb = COLOURS[0][1];
  s.hud_numbers = 1;
  return s;
}();

void Take(Set what, int value) {
  const uint32_t v = static_cast<uint32_t>(value);
  switch (what) {
    case Set::enabled: g_set.enabled = v; break;
    case Set::multiplier: g_set.multiplier_pick = v; break;
    case Set::engine: g_set.engine_pick = v; break;
    case Set::motion: g_set.motion_pick = v; break;
    case Set::reflex: g_set.reflex_pick = v; break;
    case Set::cap:
    case Set::cap_keep: g_set.fps_cap = v; break;
    case Set::overlay: g_set.overlay_pick = v; break;
    case Set::colours:
      g_set.panel_rgb = COLOURS[v % COLOUR_COUNT][0];
      g_set.accent_rgb = COLOURS[v % COLOUR_COUNT][1];
      break;
    case Set::hud_numbers: g_set.hud_numbers = v; break;
    case Set::monitor: g_set.monitor_asked = value != 0 ? GetTickCount64() : 0; break;  // "11 1": a game that started the monitor
  }
  std::printf("set %u to %d\n", static_cast<uint32_t>(what), value);
  std::fflush(stdout);
}

Stats Sample(const std::string& state, int frame) {
  Stats s;
  s.tick = GetTickCount64();
  s.pid = GetCurrentProcessId();
  s.enabled = state != "off" && g_set.enabled != 0;
  s.generating = s.enabled != 0 && (state == "on" || state == "hitch" || state == "rare" || state == "long" || state == "two" || state == "old");
  s.multiplier = s.generating ? (state == "two" ? 2 : g_set.multiplier_pick) : 1;
  s.max_multiplier = state == "two" ? 2 : state == "waiting" ? 0 : 6;
  s.base_fps = 60.f;
  s.out_fps = 60.f * static_cast<float>(s.multiplier);
  s.pace = state == "hitch" ? Pace::hitching : Pace::smooth;
  s.frame_count = FRAMES;
  for (uint32_t i = 0; i < FRAMES; ++i) {
    const uint32_t n = static_cast<uint32_t>(frame) + i;
    s.frames[i] = 16.7f + 1.2f * std::sin(static_cast<float>(n) * 1.7f) + (state == "hitch" && n % 47 == 0 ? 30.f : state == "rare" && n % 1201 == 900 ? 24.f : 0.f);
  }
  wcscpy_s(s.game, state == "long" ? L"A Game With A Very Long Window Title v1.01.748.0 (64-bit)" : L"Test Game");
  strcpy_s(s.api, "D3D11");
  strcpy_s(s.route, "HSF HELPER");
  strcpy_s(s.engine, state == "two" ? "XEMFG" : "DLSS-G");
  strcpy_s(s.motion, state == "long" ? "GAME DATA (STREAMLINE)" : "GAME DLSS (NGX)");
  s.low_fps = 54.f;
  if (state != "old") {
    s.controls = 1;
    s.frames_total = static_cast<uint64_t>(frame) + FRAMES;
    s.fps_cap = g_set.fps_cap;
    s.multiplier_pick = state == "two" ? 2 : g_set.multiplier_pick;
    s.multiplier_off = state == "two" ? 0x1E : 0;
    s.engine_pick = g_set.engine_pick;
    s.motion_pick = g_set.motion_pick;
    s.reflex_pick = g_set.reflex_pick;
    s.overlay_pick = g_set.overlay_pick;
    s.cap_min = 30;
    s.cap_max = 360;
    s.monitor_hz = 155;
    s.panel_rgb = g_set.panel_rgb;
    s.accent_rgb = g_set.accent_rgb;
    s.hud_numbers = g_set.hud_numbers;
    s.monitor_asked = g_set.monitor_asked;
  }
  if (state == "waiting") {
    s.note_kind = Note::waiting;
    strcpy_s(s.note, "The game's DLSS-G is not found yet. Turn on DLSS upscaling (any mode) or the game's own frame generation. If it never comes, try ADVANCED > USE HSF'S STREAMLINE.");
  } else if (state == "problem") {
    s.note_kind = Note::problem;
    strcpy_s(s.note, "DLSS-G's plugin did not load (see HSF.log).");
  }
  return s;
}

int Feed(const std::string& state, int seconds) {
  Writer writer;
  SetReader settings;
  const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000;
  for (int frame = 0; GetTickCount64() < end; frame += 3) {
    if (state != "old") settings.Read(Take);
    if (!writer.Write(Sample(state, frame))) return 1;
    Sleep(50);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 4 && std::string(argv[1]) == "feed") {
    for (int i = 4; i + 1 < argc; i += 2) Take(static_cast<Set>(std::atoi(argv[i])), std::atoi(argv[i + 1]));  // "9 2": setting 9 (colours) to 2
    return Feed(argv[2], std::atoi(argv[3]));
  }

  const uint32_t pid = GetCurrentProcessId();
  Stats read;
  Check(!Find(pid, &read), "no game, nothing to read");
  {
    Writer writer;
    const Stats sent = Sample("waiting", 5);
    Check(writer.Write(sent), "a game gets a block");
    Check(Find(pid, &read) && std::memcmp(&read, &sent, sizeof(read)) == 0, "the monitor reads the same numbers");

    // Torn copies: every field of one write carries the same number, so a copy made of two writes shows.
    std::atomic<bool> stop{false};
    std::thread busy([&] {
      for (uint32_t n = 1; !stop; ++n) {
        Stats s;
        s.pid = pid;
        s.enabled = s.fps_cap = n;
        for (float& f : s.frames) f = static_cast<float>(n % 1000);
        writer.Write(s);
        if (n % 8 == 0) Sleep(0);
      }
    });
    while (!Find(pid, &read) || read.fps_cap == 0) Sleep(0);  // the sample above is gone
    int whole = 0, torn = 0, missed = 0;
    for (int i = 0; i < 20000; ++i) {
      if (!Find(pid, &read)) {
        ++missed;
        continue;
      }
      bool same = read.enabled == read.fps_cap;
      for (float f : read.frames) same = same && f == static_cast<float>(read.enabled % 1000);
      ++(same ? whole : torn);
    }
    stop = true;
    busy.join();
    std::printf("      %d whole, %d torn, %d missed\n", whole, torn, missed);
    Check(torn == 0 && whole > 10000, "copies are whole while the game writes");
  }
  Check(!Find(pid, &read), "a game that closed is gone");

  // The way back: settings from the monitor.
  {
    Check(!Send(pid, Set::cap, 60), "nobody to take a setting");
    SetReader reader;
    int taken = 0, last = 0;
    const auto take = [&](Set what, int value) {
      taken += what == Set::cap ? 1 : 0;
      last = value;
    };
    reader.Read(take);
    Check(taken == 0 && Send(pid, Set::cap, 141) && Send(pid, Set::cap, 142), "two settings sent");
    reader.Read(take);
    Check(taken == 2 && last == 142, "both taken, in order");
    reader.Read(take);
    Check(taken == 2, "and only once");
    for (int i = 0; i < 40; ++i) Send(pid, Set::cap, i);
    reader.Read(take);
    Check(taken == 2 + static_cast<int>(SetBlock::SLOTS) && last == 39, "a game that fell behind takes the newest");
    // Duplicate reader for the same process must fail cleanly instead of claiming the existing mapping.
    SetReader second;
    int second_taken = 0;
    second.Read([&](Set, int) { ++second_taken; });
    Check(second_taken == 0 && Send(pid, Set::cap, 99), "duplicate reader does not take over existing mapping");
    reader.Read(take);
    Check(last == 99, "original reader still receives settings");
  }
  Check(!Send(pid, Set::cap, 60), "a game that closed takes no settings");

  // Several games: each has a block of its own, and one too many is turned away without harm.
  auto games = std::make_unique<Writer[]>(MAX_GAMES + 1);
  int placed = 0;
  for (int i = 0; i <= MAX_GAMES; ++i) {
    Stats s = Sample("on", 0);
    s.pid = 0xF0000000u + static_cast<uint32_t>(i);
    if (games[i].Write(s)) ++placed;
  }
  int found = 0;
  for (int i = 0; i < placed; ++i) found += Find(0xF0000000u + static_cast<uint32_t>(i), &read) ? 1 : 0;
  Check(placed >= 1 && placed <= MAX_GAMES && found == placed, "several games at once");
  games[0].Close();
  Stats last = Sample("on", 0);
  last.pid = 0xF0000000u + MAX_GAMES;
  Check(games[MAX_GAMES].Write(last) && Find(last.pid, &read), "a freed place is used again");

  std::printf(g_failed == 0 ? "all passed\n" : "%d failed\n", g_failed);
  return g_failed == 0 ? 0 : 1;
}
