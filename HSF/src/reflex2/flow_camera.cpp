#include "flow_camera.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <memory>

#include "../camera.h"
#include "../frame_checks.h"
#include "camera.h"
#include "common.h"
#include "feed.h"
#include "warp.h"

namespace hsf::reflex2::flowcam {
namespace {

using Microsoft::WRL::ComPtr;

constexpr float kDegrees = 57.2957795f;
// The warp needs a field of view to turn degrees into pixels. The sensitivity is measured with the same one, so the middle of the picture turns right whatever
// the game's real field of view; only the edges are a little off when it differs.
constexpr float kAssumedVfov = 60.0f / kDegrees;
constexpr int kTurns = 48;            // measured turns kept, per axis
constexpr int kTurnsToTrust = 8;      // before the first camera goes out
constexpr int64_t kMinCounts = 6;     // a mouse step smaller than this says too little
constexpr float kMinFollowPixels = 6.0f;  // a turn that should move the picture less than this says nothing about following
// The middle of the picture moved this many pixels at least and at most for a turn to be measured: LaunchPad's flow finds less than the real motion when it is
// large (Village at 30 FPS measured about a third too little), and a tiny one is mostly noise.
constexpr float kMeasureMinPixels = 2.0f, kMeasureMaxPixels = 80.0f;
constexpr int kMissesToStop = 8;  // grids in a row whose picture did not follow the mouse: a single fast flick the flow got wrong is no menu
// The game's own delay between the mouse and the picture (camera smoothing, an input read later than the frame's input marker). Each warped picture is turned from
// where HSF's camera says it was drawn: when that is off by the game's delay, every picture lands a little off, which frame generation shows 2 to 6 times per frame
// as a stutter. Measured by fitting the picture's turns to the mouse moved some milliseconds earlier, at each candidate delay.
constexpr int kPairs = 96;                     // measured turns kept for the fit
constexpr int kPairsToFit = 32;                // before the first fit, and new ones between fits
constexpr int kDelayLeastMs = -8, kDelayMostMs = 48, kDelayStepMs = 2;
constexpr float kDelayBetter = 0.9f;           // a delay is used when it explains the turns this much better than none (the rest of the error, squared)

struct Ring {
    float v[kTurns] = {};
    int count = 0, next = 0;
    void add(float x) {
        v[next] = x;
        next = (next + 1) % kTurns;
        count = std::min(count + 1, kTurns);
    }
    float median() const {
        float s[kTurns];
        std::copy(v, v + count, s);
        std::nth_element(s, s + count / 2, s + count);
        return s[count / 2];
    }
    // The share of entries with the median's sign.
    float agreement() const {
        const float m = median();
        int same = 0;
        for (int i = 0; i < count; ++i) same += (v[i] > 0) == (m > 0);
        return count ? float(same) / float(count) : 0.0f;
    }
    // The share of entries within 40% of the median: turns measured while the flow was wrong (a loading screen, a flick too fast for it) fall outside.
    float close() const {
        const float m = median();
        int near_it = 0;
        for (int i = 0; i < count; ++i) near_it += std::fabs(v[i] - m) <= 0.4f * std::fabs(m);
        return count ? float(near_it) / float(count) : 0.0f;
    }
};

struct State {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
    std::unique_ptr<frame_checks::Samples> samples;
    bool samples_ok = false, samples_failed = false;
    uint32_t submitted_index = 0;  // the frame whose grid is on the GPU
    float submitted_scale[2] = {};
    bool submitted_inverted = false;

    Ring yaw, pitch;  // degrees per count
    bool trusted = false;
    float sens_yaw = 0.0f, sens_pitch = 0.0f;
    int miss = 0, hit = 0;
    bool following = true;

    bool have_last = false;
    int64_t last_x = 0, last_y = 0;
    float cam_yaw = 0.0f, cam_pitch = 0.0f;  // radians
    int64_t log_at = 0;

    struct Pair { int64_t q0, q1; float yaw; };  // a frame's input marker time and the one before, and the turn its picture showed (degrees)
    Pair pairs[kPairs] = {};
    int pair_count = 0, pair_next = 0, pairs_new = 0;
    int64_t delay = 0;        // qpc ticks: the camera of a frame is the mouse this long before its input marker
    int delay_ms = 0;
    float delay_error = 0.0f, none_error = 0.0f;  // the rest of the error with that delay and with none, as a share of the turns (squared)
    int published = 0, no_marker = 0, grids = 0, used = 0;
};
State g;

float fx_of(float aspect) { return 1.0f / (std::tan(0.5f * kAssumedVfov) * aspect); }
float fy_of() { return 1.0f / std::tan(0.5f * kAssumedVfov); }

// How far the middle of the picture moved between the grid's frame and the one before it, as a turn: degrees to the right and up. The far half of the middle
// only, where the camera's own movement shows least. False when the middle has too few points with depth.
bool middle_turn(const float* grid, const float scale[2], bool inverted, float aspect, float& yaw, float& pitch) {
    static ::hsf::camera::Sample all[::hsf::camera::SAMPLES];
    const uint32_t n = ::hsf::camera::MakeSamples(grid, scale, all);
    static ::hsf::camera::Sample mid[::hsf::camera::SAMPLES];
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (std::fabs(all[i].x) < 0.4f && std::fabs(all[i].y) < 0.4f) mid[m++] = all[i];
    if (m < 40) return false;
    static float depths[::hsf::camera::SAMPLES];
    for (uint32_t i = 0; i < m; ++i) depths[i] = mid[i].depth;
    std::nth_element(depths, depths + m / 2, depths + m);
    const float split = depths[m / 2];
    static float dx[::hsf::camera::SAMPLES], dy[::hsf::camera::SAMPLES];
    uint32_t k = 0;
    for (uint32_t i = 0; i < m; ++i) {
        const bool distant = inverted ? mid[i].depth <= split : mid[i].depth >= split;
        if (!distant) continue;
        dx[k] = mid[i].to_x - mid[i].x;
        dy[k] = mid[i].to_y - mid[i].y;
        ++k;
    }
    if (k < 20) return false;
    std::nth_element(dx, dx + k / 2, dx + k);
    std::nth_element(dy, dy + k / 2, dy + k);
    // A point in the middle now was this far to the side in the frame before: the camera turned that way since.
    yaw = std::atan(dx[k / 2] / fx_of(aspect)) * kDegrees;
    pitch = std::atan(dy[k / 2] / fy_of()) * kDegrees;
    return true;
}

// The mouse at the time `at`, the game's delay before it; false where the history does not reach.
bool mouse_then(int64_t at, int64_t delay, int64_t& x, int64_t& y) { return camera::mouse_at(at - delay, x, y); }

// Fits the kept turns to the mouse at each candidate delay, with a sensitivity of its own each (least squares), and keeps the one that explains them best.
void fit_delay() {
    if (g.pair_count < kPairsToFit || g.pairs_new < kPairsToFit) return;
    g.pairs_new = 0;
    const int64_t ms = qpc_freq() / 1000;
    float best = 0.0f, none = 0.0f;
    int best_ms = 0;
    bool any = false;
    for (int d = kDelayLeastMs; d <= kDelayMostMs; d += kDelayStepMs) {
        double ym = 0, mm = 0, yy = 0;
        int used = 0;
        static float m[kPairs], y[kPairs];
        for (int i = 0; i < g.pair_count; ++i) {
            int64_t x0, y0, x1, y1;
            if (!mouse_then(g.pairs[i].q0, d * ms, x0, y0) || !mouse_then(g.pairs[i].q1, d * ms, x1, y1)) continue;
            m[used] = float(x1 - x0);
            y[used] = g.pairs[i].yaw;
            ym += double(y[used]) * m[used];
            mm += double(m[used]) * m[used];
            yy += double(y[used]) * y[used];
            ++used;
        }
        if (used < kPairsToFit || mm <= 0 || yy <= 0) continue;
        const double sens = ym / mm;
        double rest = 0;
        for (int i = 0; i < used; ++i) rest += (y[i] - sens * m[i]) * (y[i] - sens * m[i]);
        const float error = float(rest / yy);
        if (d == 0) none = error;
        if (!any || error < best) {
            best = error;
            best_ms = d;
            any = true;
        }
    }
    if (!any || none <= 0.0f) return;
    const int was = g.delay_ms;
    g.delay_ms = best < kDelayBetter * none ? best_ms : 0;
    g.delay = int64_t(g.delay_ms) * ms;
    g.delay_error = best;
    g.none_error = none;
    if (g.delay_ms != was)
        logf(Log::info, "camera from HSF's flow: the game turns the picture %d ms after the mouse (%.0f%% of the turns unexplained with that, %.0f%% with none)",
             g.delay_ms, 100.0f * best, 100.0f * none);
}

void judge_grid(const float* grid, uint32_t width, uint32_t height) {
    ++g.grids;
    const uint32_t k = g.submitted_index;
    int64_t x1, y1, q1, x0, y0, q0;
    if (!k || !hooks::frame_ref(k, x1, y1, q1) || !hooks::frame_ref(k - 1, x0, y0, q0)) return;
    const float aspect = height ? float(width) / float(height) : 16.0f / 9.0f;
    float yaw, pitch;
    if (!middle_turn(grid, g.submitted_scale, g.submitted_inverted, aspect, yaw, pitch)) return;
    ++g.used;
    // With the game's delay known, the mouse that made this turn is the mouse that long before each marker.
    if (g.delay) {
        int64_t dx0, dy0, dx1, dy1;
        if (mouse_then(q0, g.delay, dx0, dy0) && mouse_then(q1, g.delay, dx1, dy1)) {
            x0 = dx0, y0 = dy0, x1 = dx1, y1 = dy1;
        }
    }
    const int64_t dx = x1 - x0, dy = y1 - y0;
    // Slow-move trace (warp.cpp trace_picture): the turn the picture really made against the one the mouse says, per frame. A steady gap or one that
    // swings while the mouse moves evenly means the game smooths the mouse or turns at an uneven pace.
    if (qpc_now() < camera::g_trace_until.load())
        logf(Log::info, "trace flow frame %u: picture turned %+.4f / %+.4f degrees, the mouse %lld / %lld counts (%+.4f / %+.4f degrees at %.5f / %.5f per count), delay %d ms",
             k, yaw, pitch, (long long)dx, (long long)dy, g.sens_yaw * float(dx), g.sens_pitch * float(dy), g.sens_yaw, g.sens_pitch, g.delay_ms);
    const float px_per_degree = float(width) * 0.5f * fx_of(aspect) / kDegrees;
    const auto measurable = [&](float degrees) {
        const float px = std::fabs(degrees) * px_per_degree;
        return px >= kMeasureMinPixels && px <= kMeasureMaxPixels;
    };
    if (g.following && measurable(yaw)) {
        g.pairs[g.pair_next] = {q0, q1, yaw};
        g.pair_next = (g.pair_next + 1) % kPairs;
        g.pair_count = std::min(g.pair_count + 1, kPairs);
        ++g.pairs_new;
        fit_delay();
    }
    // While a menu holds the camera the picture does not follow, and what it shows says nothing about the sensitivity.
    if (g.following) {
        if (std::llabs(dx) >= kMinCounts && std::llabs(dx) >= 2 * std::llabs(dy) && measurable(yaw)) g.yaw.add(yaw / float(dx));
        if (std::llabs(dy) >= kMinCounts && std::llabs(dy) >= 2 * std::llabs(dx) && measurable(pitch)) g.pitch.add(pitch / float(dy));
    }
    if (!g.trusted && g.yaw.count >= kTurnsToTrust && g.yaw.agreement() >= 0.75f && g.yaw.close() >= 0.6f) {
        g.trusted = true;
        logf(Log::info, "camera from HSF's flow (the game gives none): %.5f degrees per mouse count to the side from %d turns, assumed vertical field of view %.0f degrees",
             g.yaw.median(), g.yaw.count, kAssumedVfov * kDegrees);
    }
    if (g.trusted) {
        g.sens_yaw = g.yaw.median();
        g.sens_pitch = g.pitch.count >= 5 && g.pitch.agreement() >= 0.75f && g.pitch.close() >= 0.5f ? g.pitch.median() : -std::fabs(g.sens_yaw);
    }
    // Following: the turn the mouse should have made against the one the picture shows, along the same direction.
    if (!g.trusted) return;
    const float ex = g.sens_yaw * float(dx), ey = g.sens_pitch * float(dy);
    const float expected = std::sqrt(ex * ex + ey * ey);
    if (expected * px_per_degree < kMinFollowPixels) return;
    const float along = (yaw * ex + pitch * ey) / expected;
    const float share = along / expected;
    if (share < 0.15f) {
        g.hit = 0;
        if (++g.miss >= kMissesToStop && g.following) {
            g.following = false;
            logf(Log::info, "camera from HSF's flow: the mouse moves and the picture does not (a menu with its own cursor): the camera stands still");
        }
    } else if (share > 0.5f) {
        g.miss = 0;
        if (++g.hit >= 2 && !g.following) {
            g.following = true;
            logf(Log::info, "camera from HSF's flow: the picture follows the mouse again");
        }
    }
}

void publish(uint32_t index, bool inverted, uint32_t width, uint32_t height) {
    int64_t x, y, qpc;
    if (!hooks::frame_ref(index, x, y, qpc)) {
        if (g.no_marker++ == 0) logf(Log::warning, "camera from HSF's flow: no Reflex input marker for frame %u yet", index);
        return;
    }
    // The picture of this frame shows the mouse the game's delay before its marker.
    if (g.delay) {
        int64_t dx, dy;
        if (mouse_then(qpc, g.delay, dx, dy)) x = dx, y = dy;
    }
    if (!g.have_last) {
        g.have_last = true;
        g.last_x = x;
        g.last_y = y;
    }
    if (g.following && g.trusted) {
        g.cam_yaw += g.sens_yaw * float(x - g.last_x) / kDegrees;
        g.cam_pitch = std::clamp(g.cam_pitch + g.sens_pitch * float(y - g.last_y) / kDegrees, -1.45f, 1.45f);
        g.cam_yaw = std::remainder(g.cam_yaw, 6.28318531f);
    }
    g.last_x = x;
    g.last_y = y;
    if (!g.trusted) return;
    camera::FrameCam c;
    c.has_index = true;
    c.index = index;
    c.qpc = qpc_now();
    c.present = g_warp.present_count();
    const float cy = std::cos(g.cam_yaw), sy = std::sin(g.cam_yaw), cp = std::cos(g.cam_pitch), sp = std::sin(g.cam_pitch);
    // Direct3D's left-handed world, y up: forward is +z at yaw 0, a positive yaw turns right (towards +x), a positive pitch looks up.
    const float fwd[3] = {sy * cp, sp, cy * cp};
    const float right[3] = {cy, 0.0f, -sy};
    const float up[3] = {fwd[1] * right[2] - fwd[2] * right[1], fwd[2] * right[0] - fwd[0] * right[2], fwd[0] * right[1] - fwd[1] * right[0]};
    for (int i = 0; i < 3; ++i) {
        c.fwd[i] = fwd[i];
        c.right[i] = right[i];
        c.up[i] = up[i];
    }
    c.orientation_ok = true;
    c.vfov = kAssumedVfov;
    c.aspect = height ? float(width) / float(height) : 16.0f / 9.0f;
    c.pitch = g.cam_pitch;
    c.up_axis = 1;
    c.inverted = inverted ? 1 : 0;
    c.input_delay = g.delay;
    camera::on_constants(c);
    ++g.published;
}

}  // namespace

void Frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* motion, ID3D12Resource* depth, const float scale[2], bool depth_inverted,
           uint32_t index, uint32_t width, uint32_t height) {
    // Last frame's grid first: it is for an earlier frame and only teaches the sensitivity and whether the picture follows the mouse.
    const float* grid = nullptr;
    if (g.samples_ok && g.samples->Take(grid)) judge_grid(grid, width, height);

    publish(index, depth_inverted, width, height);

    if (motion && depth && device && queue && !g.samples_failed) {
        const D3D12_RESOURCE_DESC md = motion->GetDesc(), dd = depth->GetDesc();
        if (md.Width == dd.Width && md.Height == dd.Height) {
            if (!g.samples_ok || device != g.device || queue != g.queue || md.Format != g.motion_format) {
                g.samples = std::make_unique<frame_checks::Samples>();
                g.device = device;
                g.queue = queue;
                g.motion_format = md.Format;
                const char* what = nullptr;
                HRESULT hr = S_OK;
                g.samples_ok = g.samples->Init(device, md.Format, what, hr, queue);
                if (!g.samples_ok) {
                    g.samples_failed = true;
                    logf(Log::error, "camera from HSF's flow: %s failed (0x%08X)", what ? what : "the grid", unsigned(hr));
                }
            }
            if (g.samples_ok && g.samples->Submit(motion, depth, UINT(md.Width), md.Height)) {
                g.submitted_index = index;
                g.submitted_scale[0] = scale[0];
                g.submitted_scale[1] = scale[1];
                g.submitted_inverted = depth_inverted;
            }
        }
    }

    if (ms_since(g.log_at) > 10000.0) {
        g.log_at = qpc_now();
        logf(Log::info, "camera from HSF's flow: %d cameras out, %d of %d grids read, %d side turns and %d up turns measured, %.5f / %.5f degrees per count, %s; "
             "game's delay %d ms (%.0f%% of the turns unexplained, %.0f%% with none, %d turns kept)",
             g.published, g.used, g.grids, g.yaw.count, g.pitch.count, g.sens_yaw, g.sens_pitch, g.following ? "follows the mouse" : "not following the mouse",
             g.delay_ms, 100.0f * g.delay_error, 100.0f * g.none_error, g.pair_count);
        g.published = g.used = g.grids = 0;
    }
}

}  // namespace hsf::reflex2::flowcam
