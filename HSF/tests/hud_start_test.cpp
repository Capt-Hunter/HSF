// Offline test of where in a frame Reflex 2 copies the picture before the game's HUD (src/reflex2/hud_start.h), no game and no GPU.
// hud_start_test.exe; exit code 0 = passed.
#include "../src/reflex2/hud_start.h"

#include <cstdio>
#include <vector>

using hsf::reflex2::HudStart;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

struct Draw {
    uint64_t key;
    float share;  // of the screen
};

// As hud_capture.cpp note_group: the copy is made before the first group, and anew after one that is ruled out. Returns the group it was made before, 0: none.
uint64_t Copied(const HudStart& s, const std::vector<Draw>& frame) {
    uint64_t out[32], at = 0;
    const int n = s.RuledOut(out, 32);
    for (const Draw& d : frame) {
        bool ruled = false;
        for (int i = 0; i < n; ++i) ruled = ruled || out[i] == d.key;
        if (ruled) at = 0;
        else if (!at) at = d.key;
    }
    return at;
}
uint64_t Play(HudStart& s, const std::vector<Draw>& frame, int frames, bool turning = true) {
    std::vector<uint64_t> keys;
    for (const Draw& d : frame) keys.push_back(d.key);
    uint64_t at = 0;
    for (int f = 0; f < frames; ++f) {
        at = Copied(s, frame);
        float share = 0;
        bool after = false;
        for (const Draw& d : frame) {
            after = after || d.key == at;
            if (after) share = std::max(share, d.share);
        }
        if (at && turning) s.Judge(at, share);
        s.Frame(keys.data(), int(keys.size()));
    }
    return at;
}
}  // namespace

int main() {
    const std::vector<Draw> play = {{1, 0.004f}, {2, 0.01f}, {3, 0.008f}, {4, 0.002f}};
    {
        HudStart s;
        Check(Play(s, play, 1) == 1, "the copy is made before the first group, from the first frame on");
        Check(Play(s, play, 2000) == 1, "and stays there");
    }
    {
        HudStart s;
        const std::vector<Draw> vignette = {{1, 0.004f}, {9, 0.99f}, {2, 0.01f}, {3, 0.008f}};
        Check(Play(s, vignette, 120) == 1, "a short effect over the whole screen changes nothing");
        Check(Play(s, vignette, 460) == 2, "one that is always there is stepped over");
        Check(Play(s, play, 2000) == 1, "once it is gone, the first group is back");
    }
    {
        HudStart s;
        Check(Play(s, {{1, 0.004f}, {9, 0.99f}}, 400, false) == 1, "a menu, with the camera still, says nothing");
        Check(Play(s, {{1, 0.004f}, {9, 0.99f}}, 400) != 0, "an effect with nothing after it: a copy is made all the same");
    }
    {
        HudStart s;
        Play(s, play, 10);
        for (uint64_t k = 100; k < 1000; ++k) {
            const uint64_t key[1] = {k};
            s.Frame(key, 1);
        }
        Check(Play(s, play, 3) == 1, "more places than there is room for");
        Check(Play(s, {}, 3) == 0, "nothing drawn, nothing copied");
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed != 0;
}
