// Checks how XeMFG's AUTO picks the tensor cores or the shaders (src/xmx_tensor_choice.h), with made-up cards.
#include <cstdio>
#include <deque>

#include "../src/xmx_tensor_choice.h"

using hsf::xmx::tensor::Choice;

static int g_failed = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failed;
}

// GPU times in microseconds, for the first generated frame of a real one and for the others.
struct Card {
  uint64_t shader_first, shader_later, tensor_first, tensor_later;
  uint32_t hitch_every = 0;  // every so many generated frames one takes 20 times as long
};
// Plays until AUTO decides; times come back 64 generated frames later, as in xmx.cpp. Returns the real frames it took, 0 = not within `most`.
static uint32_t Play(Choice& c, const Card& card, uint32_t frames, uint32_t most = 2000, uint32_t width = 3440, bool times = true) {
  std::deque<std::pair<uint32_t, uint64_t>> waiting;
  uint32_t n = 0;
  for (uint32_t real = 1; real <= most; ++real) {
    c.NextFrame(width, 1440, frames);
    if (c.Decided()) return real;
    for (uint32_t i = 0; i < frames; ++i) {
      uint64_t us = c.Tensor() ? (i == 0 ? card.tensor_first : card.tensor_later) : (i == 0 ? card.shader_first : card.shader_later);
      if (card.hitch_every != 0 && ++n % card.hitch_every == 0) us *= 20;
      waiting.emplace_back(c.Tag(i == 0), us * 1000);
      if (waiting.size() > 64) {
        if (times && c.Add(waiting.front().first, waiting.front().second)) return real;
        waiting.pop_front();
      }
    }
  }
  return 0;
}

int main() {
  const Card strong{1790, 1130, 1410, 820}, weak{1790, 1130, 2100, 1400}, even{1000, 1000, 990, 990};
  for (uint32_t frames : {1u, 2u, 5u}) {
    Choice c;
    const uint32_t took = Play(c, strong, frames);
    Check(took != 0 && took < 300 && c.Tensor(), "strong tensor cores: picked, within 300 real frames");
  }
  {
    Choice c;
    Check(Play(c, weak, 5) != 0 && !c.Tensor(), "weak tensor cores: shaders picked");
    Check(c.Milliseconds(false) > 1.26 && c.Milliseconds(false) < 1.27 && c.Milliseconds(true) > 1.53 && c.Milliseconds(true) < 1.55, "the times are per generated frame");
    for (int i = 0; i < 50; ++i) c.NextFrame(3440, 1440, 5);
    Check(c.Decided() && !c.Tensor(), "the answer stays");
    c.NextFrame(2560, 1440, 5);
    Check(!c.Decided(), "another size starts over");
    Check(Play(c, strong, 5, 2000, 2560) != 0 && c.Tensor(), "and can end differently");
    c.NextFrame(2560, 1440, 2);
    Check(!c.Decided(), "another multiplier starts over");
  }
  {
    Choice c;
    Check(Play(c, even, 5) != 0 && !c.Tensor(), "no real gain: shaders, the plainer way");
  }
  {
    Choice c;
    Card hitchy = strong;
    hitchy.hitch_every = 7;
    Check(Play(c, hitchy, 5) != 0 && c.Tensor() && c.Milliseconds(true) < 1.0, "hitches do not change the answer");
  }
  {
    Choice c;
    const uint32_t took = Play(c, weak, 5, 5000, 3440, false);
    Check(took > 1000 && c.Tensor() && c.Milliseconds(true) == 0, "no times at all: the tensor cores, in the end");
  }
  {
    Choice c;
    for (int i = 0; i < 100; ++i) c.NextFrame(3440, 1440, 5);
    const uint32_t old = c.Tag(true);
    c.Restart();
    Check(old != 0 && !c.Add(old, 1) && c.Tag(true) == 0, "times from before a restart are dropped");
  }
  std::printf(g_failed == 0 ? "ALL OK\n" : "%d FAILED\n", g_failed);
  return g_failed == 0 ? 0 : 1;
}
