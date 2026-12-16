#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.

#include <cmath>
#include <cstdint>

namespace hsf::reflex2::camera::input {

struct Step {
    int64_t qpc = 0;
    double dx = 0.0, dy = 0.0;    // raw counts, right and down
    double yaw = 0.0, pitch = 0.0; // camera degrees, right and up
    double degrees = 0.0;
};

inline bool stick_active(int lx, int ly, int rx, int ry) {
    return std::abs(lx) > 7849 || std::abs(ly) > 7849 || std::abs(rx) > 8689 || std::abs(ry) > 8689;
}

// Camera samples can arrive later than the game reads input. Compare the sequence of
// signed turns at several possible frame offsets. A left-right sweep can have zero net travel.
template <int N>
bool follows_sweep(const Step (&steps)[N], int next, int64_t now, int64_t frequency, double yaw, double pitch) {
    for (int half_frames = 0; half_frames <= 8; ++half_frames) {
        const int lag = half_frames / 2, blend = half_frames % 2;
        double dot = 0, mouse2 = 0, camera2 = 0;
        int agree = 0;
        for (int i = 0; i + lag + blend < N; ++i) {
            const auto& c = steps[(next + N - 1 - i) % N];
            const auto& m = steps[(next + N - 1 - i - lag) % N];
            // Reports on opposite sides of a frame boundary may drive one camera step.
            const auto& prev = steps[(next + N - 1 - i - lag - blend) % N];
            if (!prev.qpc || prev.qpc > m.qpc || m.qpc > c.qpc || c.qpc > now || now - prev.qpc > frequency * 45 / 100) break;
            if (c.qpc - prev.qpc > frequency * 14 / 100) continue;
            const double x = yaw * (m.dx + prev.dx) * 0.5, y = pitch * (m.dy + prev.dy) * 0.5;
            const double d = x * c.yaw + y * c.pitch;
            const double u = x * x + y * y, v = c.yaw * c.yaw + c.pitch * c.pitch;
            dot += d;
            mouse2 += u;
            camera2 += v;
            if (d > 0.001 && d * d > 0.5 * u * v) ++agree;
        }
        // Allow slow, coherent turns (two counts per frame at 0.056 degrees/count).
        // Require both a matching direction and a plausible response to the input.
        if (agree >= 3 && mouse2 > 0.04 && camera2 > 0.04 && camera2 > 0.04 * mouse2 && camera2 < 25.0 * mouse2 &&
            dot > 0 && dot * dot >= 0.65 * mouse2 * camera2) return true;
    }
    return false;
}

}  // namespace hsf::reflex2::camera::input
