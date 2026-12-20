// Offline test of the flow camera's mouse fit (src/reflex2/flow_fit.h), no game or GPU needed. flow_fit_test.exe; exit code 0 = passed.
// Made-up turns like BLACKTAIL's (2026-12-20): half of them with the mouse moving only up or down while the picture slides a little sideways (walking, head
// bob), and a few flow glitches. The fit must find the sensitivity and call it explained; turns that have nothing to do with the mouse must stay unexplained.

#include "../src/reflex2/flow_fit.h"

#include <cstdio>
#include <random>
#include <vector>

using hsf::reflex2::flowfit::AxisFit;
using hsf::reflex2::flowfit::Fit;

namespace {

int g_failed = 0;
constexpr int64_t kMinCounts = 6;
constexpr float kTrim = 0.2f;
constexpr float kGood = 0.3f;  // flow_camera.cpp kFitGood

void Check(bool ok, const char* what, double got) {
    std::printf("%s %s: %.4f\n", ok ? "ok  " : "FAIL", what, got);
    if (!ok) ++g_failed;
}

int32_t Step(std::mt19937& random) {
    const int32_t size = 6 + int32_t(random() % 10);
    return random() % 2 ? size : -size;
}

void TestRealTurns() {
    constexpr float kSens = 0.17f;
    for (unsigned seed = 1; seed <= 5; ++seed) {
        std::mt19937 random(seed);
        std::normal_distribution<float> noise(0.0f, 1.0f);
        std::vector<float> yaw;
        std::vector<int32_t> steps;
        for (int i = 0; i < 48; ++i) {  // a clear step to the side; every tenth a flow glitch
            const int32_t s = Step(random);
            steps.push_back(s);
            yaw.push_back(i % 10 == 0 ? 3.0f * noise(random) : kSens * s * (1.0f + 0.08f * noise(random)));
        }
        for (int i = 0; i < 48; ++i) {  // the mouse moved up or down only; the picture slid sideways a little
            steps.push_back(int32_t(random() % 7) - 3);
            yaw.push_back(0.6f * noise(random));
        }
        // What the fit did before: every turn, none left out.
        double ym = 0, mm = 0, yy = 0;
        for (size_t i = 0; i < yaw.size(); ++i) ym += double(yaw[i]) * steps[i], mm += double(steps[i]) * steps[i], yy += double(yaw[i]) * yaw[i];
        const double old_error = (yy - (ym / mm) * ym) / yy;
        const AxisFit f = Fit(yaw.data(), steps.data(), int(yaw.size()), kMinCounts, kTrim);
        char what[160];
        std::snprintf(what, sizeof(what), "seed %u: explained (unexplained share; all turns, none left out, was %.2f)", seed, old_error);
        Check(f.error <= kGood, what, f.error);
        std::snprintf(what, sizeof(what), "seed %u: sensitivity within 5%% of %.2f", seed, kSens);
        Check(std::fabs(f.sens - kSens) <= 0.05 * kSens, what, f.sens);
        std::snprintf(what, sizeof(what), "seed %u: clear turns", seed);
        Check(f.clear == 48, what, f.clear);
    }
}

void TestRandomTurns() {
    for (unsigned seed = 1; seed <= 20; ++seed) {
        std::mt19937 random(100 + seed);
        std::normal_distribution<float> noise(0.0f, 1.5f);
        std::vector<float> yaw;
        std::vector<int32_t> steps;
        for (int i = 0; i < 96; ++i) steps.push_back(Step(random)), yaw.push_back(noise(random));
        const AxisFit f = Fit(yaw.data(), steps.data(), 96, kMinCounts, kTrim);
        char what[120];
        std::snprintf(what, sizeof(what), "seed %u: turns with nothing to do with the mouse stay unexplained", seed);
        Check(f.error > kGood, what, f.error);
    }
}

void TestNoClearTurns() {
    const float yaw[4] = {0.1f, -0.2f, 0.3f, 0.0f};
    const int32_t steps[4] = {1, -2, 5, 0};
    const AxisFit f = Fit(yaw, steps, 4, kMinCounts, kTrim);
    Check(f.clear == 0 && f.sens == 0.0 && f.error == 1.0f, "no clear step: nothing fitted", f.error);
}

}  // namespace

int main() {
    TestRealTurns();
    TestRandomTurns();
    TestNoClearTurns();
    std::printf(g_failed == 0 ? "passed\n" : "%d FAILED\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
