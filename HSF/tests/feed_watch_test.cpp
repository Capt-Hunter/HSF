// Checks the count of real frames that got their own data, an older frame's or none (src/feed_watch.h).
#include <cstdio>
#include <cstring>

#include "../src/feed_watch.h"

static int g_failed = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failed;
}
static bool Says(hsf::FeedWatch& w, const char* want) {
  char text[400] = "";
  const bool any = w.Report(text, sizeof(text));
  std::printf("      %s\n", any ? text : "(nothing)");
  return any && std::strstr(text, want) != nullptr;
}

int main() {
  hsf::FeedWatch w;
  char text[400];
  Check(!w.Report(text, sizeof(text)), "nothing to say at the start");

  double now = 0;
  for (uint32_t f = 1; f <= 10; ++f, now += 10) {
    w.Fed(f, f, 0.1);
    w.PresentStart(f, f, now);
  }
  Check(Says(w, "10 real frames, 10 with their own data, 0 with an older frame's, 0 with none; fed 10 times"), "each frame its own");

  for (uint32_t f = 11; f <= 20; ++f, now += 10) {
    w.Fed(f, f - 1, 0.1);  // handed over while the frame before was shown
    if (f % 2 == 0) w.Fed(f, f, 0.1);
    w.PresentStart(f, f, now);
  }
  Check(Says(w, "10 real frames, 5 with their own data, 5 with an older frame's, 0 with none; fed 15 times"), "every other frame late");

  w.PresentStart(21, 21, now);
  Check(!w.PresentStart(21, 21, now), "the same frame twice counts once");
  now += 40;
  w.Fed(5, 22, 0.1);  // an old frame in the same place of the ring
  w.PresentStart(22, 22, now);
  w.Skipped();
  Check(Says(w, "2 real frames, 0 with their own data, 0 with an older frame's, 2 with none; fed 1 times, 1 repeats"), "no data, and one repeat");

  w.Fed(23, 23, 3.5);
  Check(Says(w, "does not say when it presents"), "a game with no markers");
  w.Fed(UINT32_MAX, 1, 0);
  w.PresentStart(UINT32_MAX, 1, now);
  w.Fed(0, 2, 0);
  w.PresentStart(0, 2, now + 100);
  Check(Says(w, "2 real frames, 2 with their own data") , "frame numbers that wrap around");
  std::printf("%s\n", g_failed == 0 ? "ALL OK" : "FAILED");
  return g_failed == 0 ? 0 : 1;
}
