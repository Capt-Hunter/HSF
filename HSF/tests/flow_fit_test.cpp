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

// A stick held and let go in random pushes, through 3 response curves and 5 ramps like camera::stick_at, and a game that uses one of them `late` ms after it.
constexpr int kCurves = 3, kRamps = 5, kModels = kCurves * kRamps, kDelays = 29, kFirstMs = -8, kStepMs = 2;
constexpr int kRampMs[kRamps] = {0, 40, 80, 140, 220};
struct StickRun {
    std::vector<double> sum[kModels][2];  // each millisecond
    std::vector<float> yaw, pitch;
    std::vector<int> at;  // the frames' times
    static constexpr int kFrame = 25;

    StickRun(unsigned seed, int model, int late, float sens_x, float sens_y, float noise_deg, int turns) {
        std::mt19937 random(seed);
        std::normal_distribution<float> noise(0.0f, 1.0f);
        const int length = 400 + turns * kFrame + 400;
        for (auto& m : sum) m[0].resize(length), m[1].resize(length);
        double push[2] = {}, ramp[kModels][2] = {};
        int until = 0;
        for (int t = 1; t < length; ++t) {
            if (t >= until) {
                until = t + 80 + int(random() % 300);
                for (double& p : push) p = random() % 3 == 0 ? 0.0 : (0.25 + 0.75 * double(random() % 1000) / 1000.0) * (random() % 2 ? 1 : -1);
            }
            for (int m = 0; m < kModels; ++m)
                for (int axis = 0; axis < 2; ++axis) {
                    const double v = std::copysign(std::pow(std::fabs(push[axis]), m / kRamps + 1), push[axis]);
                    const int r = kRampMs[m % kRamps];
                    ramp[m][axis] += (v - ramp[m][axis]) * (r ? 1.0 - std::exp(-1.0 / r) : 1.0);
                    sum[m][axis][t] = sum[m][axis][t - 1] + ramp[m][axis] * 1000.0;
                }
        }
        for (int i = 0; i < turns; ++i) {
            const int t = 400 + i * kFrame;
            at.push_back(t);
            const auto turn = [&](int axis) { return sum[model][axis][t - late] - sum[model][axis][t - late - kFrame]; };
            const bool glitch = i % 12 == 5;
            yaw.push_back(glitch ? 4.0f * noise(random) : float(sens_x * turn(0)) + noise_deg * noise(random));
            pitch.push_back(glitch ? 4.0f * noise(random) : float(sens_y * turn(1)) + noise_deg * noise(random));
        }
    }
    int32_t step(int i, bool vertical, int m, int j) const {
        const int t = at[size_t(i)] - (kFirstMs + j * kStepMs);
        return int32_t(sum[m][vertical][size_t(t)] - sum[m][vertical][size_t(t - kFrame)]);
    }
    hsf::reflex2::flowfit::ModelFit fit(int keep_model = -1, int keep_delay = -1) const {
        return hsf::reflex2::flowfit::FitModels(yaw.data(), pitch.data(), int(yaw.size()), kModels, kDelays, kModels - 1, 1000, kTrim, keep_model, keep_delay,
                                                [this](int i, bool vertical, int m, int j) { return step(i, vertical, m, j); });
    }
};

void TestStick() {
    constexpr float kSide = 0.00018f, kUp = -0.00011f;  // Village's good run, and a slower turn up and down
    char what[160];
    for (const int model : {0, 1, 6, 12})
        for (unsigned seed = 1; seed <= 3; ++seed) {
            const auto f = StickRun(seed, model, 12, kSide, kUp, 0.15f, 96).fit();
            std::snprintf(what, sizeof(what), "stick, curve %d, ramp %d ms, seed %u: side explained", model / kRamps + 1, kRampMs[model % kRamps], seed);
            Check(f.ok && f.side.error <= kGood, what, f.side.error);
            Check(f.up.error <= 0.35f, "  up and down explained", f.up.error);
            // Speed over a long push: the same whatever ramp is found; a neighbouring curve gives another scale.
            Check(f.model / kRamps == model / kRamps, "  the curve", f.model / kRamps + 1);
            Check(std::fabs(f.side.sens - kSide) <= 0.12 * kSide, "  the speed to the side", f.side.sens * 1e4);
            Check(std::fabs(f.up.sens - kUp) <= 0.15 * -kUp, "  the speed up and down", f.up.sens * 1e4);
        }
    // Turns that only the corner of the range, or something outside it, explains.
    for (unsigned seed = 1; seed <= 3; ++seed) {
        const StickRun late(seed, 0, 120, kSide, kUp, 0.05f, 96);
        const auto f = late.fit();
        std::snprintf(what, sizeof(what), "stick, 120 ms late, seed %u: nothing at the end of the range is taken", seed);
        Check(!f.ok || (f.delay > 0 && f.delay < kDelays - 1 && f.model != kModels - 1), what, f.delay);
    }
    // The fit in use stays while it is about as good.
    const StickRun run(7, 1, 12, kSide, kUp, 1.2f, 96);
    const auto first = run.fit();
    const int beside = first.delay + 1;
    const auto second = run.fit(first.model, beside);
    Check(second.model == first.model && second.delay == beside, "the stick's fit in use stays while no other is clearly better", second.delay);
}

void TestSanity() {
    using namespace hsf::reflex2::flowfit;
    Check(AtEnd(0, kDelays) && AtEnd(kDelays - 1, kDelays) && !AtEnd(10, kDelays), "the ends of the range", 1);
    Check(!SaneRatio(0.1916, -0.0171), "BLACKTAIL's saved fit is refused", 0.1916 / 0.0171);
    Check(SaneRatio(0.17, -0.17) && SaneRatio(0.17, 0.08) && !SaneRatio(0.17, 0.0), "ordinary ones are not", 1);
}

}  // namespace

int main() {
    TestRealTurns();
    TestRandomTurns();
    TestNoClearTurns();
    TestStick();
    TestSanity();
    std::printf(g_failed == 0 ? "passed\n" : "%d FAILED\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
