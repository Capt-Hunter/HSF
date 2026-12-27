// Checks which of the game's frames is taken as the one being drawn (src/frame_pick.h).
#include <cstdio>

#include "../src/frame_pick.h"

static int g_failed = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failed;
}
static int g_tokens[4096];
static const void* T(uint32_t i) { return &g_tokens[i % 4096]; }
static bool Is(const hsf::FramePick& p, uint64_t now, uint32_t want) {
  uint32_t index = UINT32_MAX;
  return p.Drawn(now, &index) == T(want) && index == want;
}
static bool None(const hsf::FramePick& p, uint64_t now) {
  uint32_t index = 0;
  return p.Drawn(now, &index) == nullptr;
}

int main() {
  hsf::FramePick p;
  Check(None(p, 0), "nothing known yet");
  p.Asked(T(10), 10);
  Check(None(p, 0), "asked, never presented: not known");
  p.Presented(9, 1000);
  Check(Is(p, 1000, 10), "after 9's present, 10 is drawn");
  p.Asked(T(11), 11);
  p.Asked(T(12), 12);
  Check(Is(p, 1001, 10), "the game thread is ahead: still 10");
  // Gothic: the thread that draws asks for the next frame before this one's HUD, or for this one only after it.
  bool all = true;
  uint64_t now = 2000;
  hsf::FramePick g;
  g.Asked(T(0), 0);
  g.Presented(UINT32_MAX, now);
  for (uint32_t n = 1; n < 3000; ++n) {
    now += 8;
    g.Asked(T(n + 1), n + 1);
    if (n % 3 != 0) g.Asked(T(n), n);
    if (n % 5 == 0) g.Asked(T(n + 2), n + 2);
    if (n > 2 && !Is(g, now, n)) all = false;
    if (n % 3 == 0) g.Asked(T(n), n);
    if (n > 2 && !Is(g, now, n)) all = false;  // up to the present itself
    g.Presented(n, now + 4);
  }
  Check(all, "any order of asking: always the frame being drawn");
  Check(None(g, now + 4 + hsf::FramePick::GONE_MS + 1), "no present for a while: not known");
  // The game skips a number.
  hsf::FramePick s;
  s.Presented(20, 1);
  s.Asked(T(22), 22);
  s.Asked(T(23), 23);
  Check(Is(s, 1, 22), "a number left out: the next one asked for");
  // The game starts counting again.
  hsf::FramePick r;
  r.Asked(T(500), 500);
  r.Asked(T(501), 501);
  r.Presented(500, 1);
  r.Asked(T(0), 0);
  r.Asked(T(1), 1);
  r.Presented(0, 2);
  Check(Is(r, 2, 1), "counting starts again: old numbers do not count");
  r.Asked(nullptr, 2);
  r.Asked(T(3), UINT32_MAX);
  Check(Is(r, 2, 1), "a token that could not be read changes nothing");
  hsf::FramePick m;
  m.Presented(5, 1);
  m.Asked(T(6), 6);
  m.Asked(T(7), 6);
  uint32_t index = 0;
  Check(m.Drawn(1, &index) == T(7) && index == 6, "asked again for the same frame: the newest token");
  m.Reset();
  Check(None(m, 1), "reset");
  std::printf("%s\n", g_failed == 0 ? "ALL OK" : "FAILED");
  return g_failed == 0 ? 0 : 1;
}
