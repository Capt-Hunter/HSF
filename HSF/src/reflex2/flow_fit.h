// One axis of the flow camera's mouse fit (flow_camera.cpp): how many degrees the picture turns per mouse count, from turns the picture showed and the mouse
// steps at one candidate delay. Header only, so tests/flow_fit_test.cpp checks it with no game.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace hsf::reflex2::flowfit {

struct AxisFit {
    double sens = 0.0;   // degrees per count, 0 when nothing to fit
    double rest = 0.0;   // the sum of (turn - sens * step)^2 over the turns kept
    double yy = 0.0;     // the sum of turn^2 over them
    float error = 1.0f;  // rest / yy: the share of the turns the mouse does not explain
    int clear = 0;       // turns with a clear mouse step this way
};

// Only turns with a clear mouse step this way (|step| >= min_counts) count. A turn the mouse made the other way says nothing about this one: the picture
// sliding this way meanwhile (walking, head bob, an animation) counted as unexplained, and in BLACKTAIL (2026-12-20) that kept half the turns unexplained
// at the right sensitivity. Least squares through 0, then the `trim` share of them the fit explains worst (a flow glitch, something big crossing the
// middle) are dropped and it is solved again, a few times. Random turns stay mostly unexplained after that, so a bad fit still shows.
inline AxisFit Fit(const float* turns, const int32_t* steps, int n, int64_t min_counts, float trim) {
    AxisFit f;
    constexpr int kMost = 256;
    int kept[kMost];
    int count = 0;
    for (int i = 0; i < n && count < kMost; ++i)
        if (std::llabs(steps[i]) >= min_counts) kept[count++] = i;
    f.clear = count;
    if (count == 0) return f;
    const auto solve = [&](const int* use, int m) {
        double ym = 0, mm = 0, yy = 0;
        for (int k = 0; k < m; ++k) {
            const int i = use[k];
            ym += double(turns[i]) * steps[i];
            mm += double(steps[i]) * steps[i];
            yy += double(turns[i]) * turns[i];
        }
        f.yy = yy;
        if (mm <= 0 || yy <= 0) {
            f.sens = 0.0;
            f.rest = yy;
            f.error = 1.0f;
            return;
        }
        f.sens = ym / mm;
        f.rest = std::max(0.0, yy - f.sens * ym);
        f.error = float(f.rest / yy);
    };
    solve(kept, count);
    const int drop = int(float(count) * trim);
    if (drop <= 0 || f.sens == 0.0) return f;
    // Again from each better sensitivity: the first one leans toward the glitches, so which turns are the worst changes a little.
    for (int round = 0; round < 4 && f.sens != 0.0; ++round) {
        const double sens = f.sens;
        std::sort(kept, kept + count, [&](int a, int b) {
            const double ra = turns[a] - sens * steps[a], rb = turns[b] - sens * steps[b];
            return ra * ra < rb * rb;
        });
        solve(kept, count - drop);
    }
    return f;
}

// A delay at either end of the range searched is where the fit ran out of room, not a measurement: the real one is outside, or the turns fit nothing.
constexpr bool AtEnd(int delay, int delays) { return delay <= 0 || delay >= delays - 1; }

// Turning up and down is slower than to the side in many games, but not more than this many times (or the other way round): then one of the two is wrong.
// BLACKTAIL (2026-12-20) had 0.19 degrees per count to the side saved with 0.017 up and down.
constexpr double kMostApart = 5.0;
inline bool SaneRatio(double side, double up) {
    const double a = std::fabs(side), b = std::fabs(up);
    return a > 0.0 && b > 0.0 && a <= kMostApart * b && b <= kMostApart * a;
}

struct ModelFit {
    bool ok = false;  // false: no model has its best delay inside the range
    AxisFit side, up;
    float error = 1.0f;  // both axes together
    int model = 0, delay = 0;
};

// The stick's fit: which of `models` response shapes and `delays` delays explains the turns best. step(i, vertical, model, delay) is turn i's stick step.
// A turn counts for an axis when the stick clearly moved that way through model 0 at any delay, so every shape and delay is judged on the same turns (a
// steeper curve gives smaller numbers and would otherwise be judged on fewer of them), and turning on after the release still counts.
// First every pair by plain least squares, then only the best few shapes, near their best delay, with the worst turns left out (Fit), which costs a sort each.
// A shape whose best delay is at an end of the range is left out, and so is the last shape of all (`corner`), the steepest curve with the slowest ramp: Village
// (2026-12-20) saved exactly that with the longest delay. `keep_model` and `keep_delay` (the ones in use, -1: none) stay unless another is clearly better.
template <typename Step>
ModelFit FitModels(const float* yaws, const float* pitches, int n, int models, int delays, int corner, int64_t min_step, float trim, int keep_model, int keep_delay,
                   const Step& step) {
    constexpr int kMost = 256, kMostModels = 32, kTry = 4, kAround = 3;
    constexpr float kKeep = 0.95f;
    n = std::min(n, kMost);
    models = std::min(models, kMostModels);
    int used[2][kMost], count[2] = {};
    float turns[2][kMost];
    double all = 0.0;
    for (int axis = 0; axis < 2; ++axis)
        for (int i = 0; i < n; ++i) {
            int64_t most = 0;
            for (int j = 0; j < delays; ++j) most = std::max<int64_t>(most, std::llabs(step(i, axis != 0, 0, j)));
            if (most < min_step) continue;
            const float t = axis ? pitches[i] : yaws[i];
            turns[axis][count[axis]] = t;
            used[axis][count[axis]++] = i;
            all += double(t) * t;
        }
    ModelFit best;
    best.side.clear = count[0];
    best.up.clear = count[1];
    if (!(all > 0.0)) return best;
    float plain[kMostModels];
    int at[kMostModels], order[kMostModels];
    for (int m = 0; m < models; ++m) {
        plain[m] = 2.0f;
        at[m] = 0;
        order[m] = m;
        for (int j = 0; j < delays; ++j) {
            double rest = 0.0;
            for (int axis = 0; axis < 2; ++axis) {
                double ym = 0, mm = 0, yy = 0;
                for (int k = 0; k < count[axis]; ++k) {
                    const double s = step(used[axis][k], axis != 0, m, j), t = turns[axis][k];
                    ym += t * s;
                    mm += s * s;
                    yy += t * t;
                }
                rest += mm > 0 ? std::max(0.0, yy - ym * ym / mm) : yy;
            }
            const float e = float(rest / all);
            if (e < plain[m]) plain[m] = e, at[m] = j;
        }
    }
    std::sort(order, order + models, [&](int a, int b) { return plain[a] < plain[b]; });
    const auto fit = [&](int m, int j) {
        ModelFit f;
        f.model = m;
        f.delay = j;
        int32_t steps[kMost];
        for (int axis = 0; axis < 2; ++axis) {
            for (int k = 0; k < count[axis]; ++k) steps[k] = step(used[axis][k], axis != 0, m, j);
            (axis ? f.up : f.side) = Fit(turns[axis], steps, count[axis], 0, trim);
        }
        const double yy = f.side.yy + f.up.yy;
        f.error = yy > 0 ? float((f.side.rest + f.up.rest) / yy) : 1.0f;
        f.ok = true;
        return f;
    };
    ModelFit kept;
    int tried = 0;
    for (int o = 0; o < models && tried < kTry; ++o) {
        const int m = order[o];
        if (m == corner) continue;
        ++tried;
        ModelFit here;
        for (int j = std::max(0, at[m] - kAround); j <= std::min(delays - 1, at[m] + kAround); ++j) {
            const ModelFit f = fit(m, j);
            if (!here.ok || f.error < here.error) here = f;
        }
        if (here.ok && !AtEnd(here.delay, delays) && (!best.ok || here.error < best.error)) best = here;
    }
    if (keep_model >= 0 && keep_model < models && keep_model != corner && !AtEnd(keep_delay, delays)) kept = fit(keep_model, keep_delay);
    if (best.ok && kept.ok && kept.error * kKeep <= best.error) best = kept;
    return best;
}

}  // namespace hsf::reflex2::flowfit
