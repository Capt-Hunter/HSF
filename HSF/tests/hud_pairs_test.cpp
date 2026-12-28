// Offline test of how Reflex 2 pairs the picture before the game's HUD with the one after it (src/reflex2/hud_pairs.h), no game and no GPU.
// hud_pairs_test.exe; exit code 0 = passed.
#include "../src/reflex2/hud_pairs.h"

#include <cstdio>

using Book = hsf::reflex2::PairBook<4>;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}
}  // namespace

int main() {
    int a, b, c;  // command lists
    {
        // The next frame is recorded before the last one is shown, so both were given number 10 at recording time.
        Book k;
        const int first = k.Begin(&a, 10, 0, -100, 0);
        Check(k.End(&a) == first, "a pair stays on its list");
        k.Submit(&a, false);
        const int second = k.Begin(&b, 10, 5, -100, 0);
        Check(second != first, "the next frame's copy does not touch the pair before it");
        Check(k.Show(10) == first, "frame 10 gets the pair that was sent");
        Check(k.Take(10, -100, 1) == first, "and shows it");
        Check(k.End(&b) == second, "the next frame's pair is finished");
        k.Submit(&b, false);
        Check(k.Show(11) == second && k[second].said == 10 && k[second].index == 11, "it becomes frame 11, whatever it was called");
        Check(k.Take(11, -100, 2) == second && k.Take(12, -100, 3) == -1, "each frame has its own, or none");
    }
    {
        // Two threads record at once.
        Book k;
        const int x = k.Begin(&a, 1, 0, -100, 0), y = k.Begin(&b, 1, 0, -100, 0);
        Check(x != y && k.End(&b) == y && k.End(&a) == x, "two lists at once keep their own");
        Check(k.End(&c) == -1, "a list without a copy before the HUD makes no pair");
    }
    {
        // Effects blended onto the picture first, then the HUD: the last run counts.
        Book k;
        const int x = k.Begin(&a, 1, 0, -100, 0);
        Check(k.Begin(&a, 1, 0, -100, 0) == x, "a later run on the list takes over");
        k.Submit(&a, false);
        Check(k.Show(1) == -1, "a list sent with no HUD makes no pair");
    }
    {
        // What the GPU still reads is left alone.
        Book k;
        int lists[8];
        for (uint32_t i = 0; i < 4; ++i) {
            k.Begin(&lists[i], i, 0, -100, 0);
            k.End(&lists[i]);
            k.Submit(&lists[i], false);
            k.Show(i);
            k.Take(i, -100, i + 1);
        }
        Check(k.Begin(&lists[4], 4, 0, -100, 0) == -1, "no slot while the GPU reads them all");
        Check(k.Begin(&lists[4], 4, 0, -100, 1) == 0, "the first one read is the first one free");
    }
    {
        // The warp rests: nobody takes the pairs.
        Book k;
        int lists[2];
        bool ok = true;
        for (uint32_t i = 0; i < 50; ++i) {
            ok &= k.Begin(&lists[i % 2], i, int64_t(i), int64_t(i) - 100, 0) >= 0;
            k.End(&lists[i % 2]);
            k.Submit(&lists[i % 2], false);
            ok &= k.Show(i) >= 0;
        }
        Check(ok, "pairs nobody takes make room");
    }
    {
        // The game's own frame tokens: numbered when sent.
        Book k;
        const int x = k.Begin(&a, 7, 0, -100, 0);
        k.End(&a);
        Check(k.Take(7, -100, 1) == -1, "nothing before the list is sent");
        k.Submit(&a, true);
        Check(k.Take(7, -100, 1) == x, "the game's own number is kept");
    }
    std::printf(g_failed ? "%d FAILED\n" : "passed\n", g_failed);
    return g_failed ? 1 : 0;
}
