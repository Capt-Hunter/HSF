// Offline test of how Reflex 2 finds what turns with the camera (src/reflex2/near_still.h), no game and no GPU. near_still_test.exe; exit code 0 = passed.
#include "../src/reflex2/near_still.h"

#include <cstdio>
#include <random>

using hsf::reflex2::NearStill;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what, float got) {
    std::printf("%s %s: %.3f\n", ok ? "ok  " : "FAIL", what, got);
    if (!ok) ++g_failed;
}

// `held`: points of 500 that do not move, at `held_from` to `held_to`; the rest is scenery from `scene_from` on. A few of both are seen wrong.
float Run(int turns, int held, float held_from, float held_to, float scene_from, float noise) {
    std::mt19937 random(5);
    std::uniform_real_distribution<float> any(0.0f, 1.0f);
    std::normal_distribution<float> off(0.0f, noise);
    NearStill n;
    for (int t = 0; t < turns; ++t) {
        const float tx = (any(random) < 0.5f ? -1.0f : 1.0f) * (10.0f + 40.0f * any(random)), ty = 5.0f * (any(random) - 0.5f);
        n.Turn();
        for (int i = 0; i < 500; ++i) {
            const bool still = i < held;
            const bool wrong = any(random) < 0.05f;
            const float at = still ? held_from + (held_to - held_from) * any(random) : scene_from * std::exp2(6.0f * any(random));
            const float k = still != wrong ? 0.0f : 1.0f;
            n.Point(at, tx * k + off(random), ty * k + off(random), tx, ty);
        }
    }
    return n.Limit();
}
}  // namespace

int main() {
    float v = Run(60, 60, 0.25f, 0.7f, 1.2f, 1.0f);
    Check(v >= 0.6f && v <= 1.2f, "first person: the hands and the weapon, not the scenery", v);
    v = Run(60, 0, 1.0f, 1.0f, 1.0f, 1.0f);
    Check(v == 0.0f, "nothing in the hands: nothing is held", v);
    v = Run(60, 60, 2.0f, 3.0f, 0.8f, 1.0f);
    Check(v == 0.0f, "third person: the ground before the character moves, so nothing is held", v);
    v = Run(8, 60, 0.25f, 0.7f, 1.2f, 1.0f);
    Check(v == 0.0f, "too few turns to say", v);
    v = Run(60, 500, 0.3f, 50.0f, 1.0f, 1.0f);
    Check(v == 0.0f, "a picture that does not move at all: nothing is held", v);
    Check(std::fabs(NearStill::Distance(1.0f, true) - 0.1f) < 1e-6f && std::fabs(NearStill::Distance(0.0f, false) - 0.1f) < 1e-6f, "the near plane, both depth directions", 0.1f);
    Check(std::fabs(NearStill::Distance(0.01f, true) - 10.0f) < 1e-3f, "reversed depth 0.01 is 100 near planes away", NearStill::Distance(0.01f, true));
    std::printf(g_failed ? "%d FAILED\n" : "passed\n", g_failed);
    return g_failed ? 1 : 0;
}
