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

}  // namespace hsf::reflex2::flowfit
