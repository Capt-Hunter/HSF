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
#include "settings.h"
#include "warp.h"

namespace hsf::reflex2::flowcam {
namespace {
std::atomic<int64_t> g_frame_qpc{0};
std::atomic<bool> g_trusted{false};  // the sensitivity is measured or loaded (Learning)

using Microsoft::WRL::ComPtr;

constexpr float kDegrees = 57.2957795f;
// The warp needs a field of view to turn degrees into pixels. The sensitivity is measured with the same one, so the middle of the picture turns right whatever
// the game's real field of view; only the edges are a little off when it differs.
constexpr float kAssumedVfov = 60.0f / kDegrees;
constexpr int64_t kMinCounts = 6;     // a mouse step smaller than this says too little
constexpr float kMinFollowPixels = 6.0f;  // a turn that should move the picture less than this says nothing about following
// The middle of the picture moved this many pixels at least and at most for a turn to be measured: LaunchPad's flow finds less than the real motion when it is
// large (Village at 30 FPS measured about a third too little), and a tiny one is mostly noise.
constexpr float kMeasureMinPixels = 2.0f, kMeasureMaxPixels = 80.0f;
constexpr int kMissesToStop = 8;  // grids in a row whose picture did not follow the mouse: a single fast flick the flow got wrong is no menu
// The game's own delay between the mouse and the picture (camera smoothing, an input read later than the frame's input marker). Each warped picture is turned from
// where HSF's camera says it was drawn: when that is off by the game's delay, every picture lands a little off, which frame generation shows 2 to 6 times per frame
// as a stutter. Measured by fitting the picture's turns to the mouse moved some milliseconds earlier, at each candidate delay.
// The sensitivity comes from the same fit (2026-12-20): measured on its own, each turn was set against the mouse at no delay, Village's 30 ms put most of
// them a frame off, and only about a third agreed, so it took half a minute or never trusted. The fit finds the delay and the sensitivity together.
constexpr int kPairs = 96;                     // measured turns kept for the fit
constexpr int kPairsToFit = 16;                // before the first fit
constexpr int kRefitEvery = 8;                 // new turns between fits
constexpr int kDelayLeastMs = -8, kDelayMostMs = 48, kDelayStepMs = 2;
constexpr int kDelays = (kDelayMostMs - kDelayLeastMs) / kDelayStepMs + 1;
constexpr int kDelayNone = -kDelayLeastMs / kDelayStepMs;  // the candidate with no delay
constexpr float kDelayBetter = 0.9f;           // a delay is used when it explains the turns this much better than none (the rest of the error, squared)
constexpr float kFitGood = 0.3f;               // at most this share of the side turns unexplained for the fit to set the sensitivity
constexpr float kFitGoodPitch = 0.35f;
constexpr int kFitTurnsSide = 8, kFitTurnsUp = 6;  // turns with a clear mouse step that way, for a fit to say anything about it
constexpr double kSaveEveryMs = 10000.0;

struct State {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
    std::unique_ptr<frame_checks::Samples> samples;
    bool samples_ok = false, samples_failed = false;
    uint32_t submitted_index = 0;  // the frame whose grid is on the GPU
    float submitted_scale[2] = {};
    bool submitted_inverted = false;

    bool trusted = false;
    bool loaded = false;  // the sensitivity came from HSF.ini, measured in an earlier session of this game; the first good fit replaces it
    float sens_yaw = 0.0f, sens_pitch = 0.0f;  // degrees per count
    int miss = 0, hit = 0;
    bool following = true;
    bool load_tried = false;
    int64_t saved_at = 0;
    float saved_yaw = 0.0f, saved_pitch = 0.0f;
    int saved_delay = 0;
    float fit_yaw_error = 0.0f, fit_pitch_error = 0.0f;  // the last fit's rest at its delay, as a share of the turns (squared)
    int fit_side = 0, fit_up = 0;                         // and its turns with a clear mouse step each way

    bool have_last = false;
    int64_t last_x = 0, last_y = 0;
    float cam_yaw = 0.0f, cam_pitch = 0.0f;  // radians
    int64_t log_at = 0;

    // A turn the picture showed (degrees) and the mouse step at each candidate delay before the frame's input marker and the one before. The steps are read
    // when the turn is measured: the mouse history reaches back about two seconds, and turns come slowly while the player looks around a little.
    struct Pair { float yaw, pitch; int32_t mx[kDelays], my[kDelays]; };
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

int delay_slot(int ms) { return std::clamp((ms - kDelayLeastMs) / kDelayStepMs, 0, kDelays - 1); }

// This game's measurement from an earlier session (HSF.ini, written by save_if_changed), once: the warp then works from the first frame, and the fit keeps
// checking it and replaces it once it has measured again (the player may have changed the game's mouse sensitivity since).
void load_saved() {
    if (g.load_tried) return;
    g.load_tried = true;
    float yaw = 0.0f, pitch = 0.0f;
    int delay_ms = 0;
    if (!load_flow_camera(yaw, pitch, delay_ms)) return;
    g.sens_yaw = yaw;
    g.sens_pitch = pitch;
    g.delay_ms = kDelayLeastMs + delay_slot(delay_ms) * kDelayStepMs;
    g.delay = int64_t(g.delay_ms) * (qpc_freq() / 1000);
    g.saved_yaw = yaw;
    g.saved_pitch = pitch;
    g.saved_delay = g.delay_ms;
    g.trusted = g.loaded = true;
    g_trusted = true;
    logf(Log::info, "camera from HSF's flow: this game's saved measurement, %.5f / %.5f degrees per mouse count, the game's delay %d ms (measured again while you play)",
         yaw, pitch, g.delay_ms);
}

// Writes the measurement to HSF.ini when it changed, at most every ten seconds: the next session of this game starts with it and needs no measuring.
void save_if_changed() {
    if (!g.trusted || g.loaded) return;
    const bool changed = std::fabs(g.sens_yaw - g.saved_yaw) > 0.03f * std::fabs(g.sens_yaw) || std::fabs(g.sens_pitch - g.saved_pitch) > 0.03f * std::fabs(g.sens_pitch) ||
                         std::abs(g.delay_ms - g.saved_delay) >= 4;
    if (!changed || (g.saved_at && ms_since(g.saved_at) < kSaveEveryMs)) return;
    save_flow_camera(g.sens_yaw, g.sens_pitch, g.delay_ms);
    g.saved_yaw = g.sens_yaw;
    g.saved_pitch = g.sens_pitch;
    g.saved_delay = g.delay_ms;
    g.saved_at = qpc_now();
}

// Fits the kept turns to the mouse at each candidate delay, with a sensitivity of its own each and per axis (least squares), and keeps the delay that explains
// them best. A fit that explains the side turns well sets the sensitivity: the first one lets the cameras out.
void fit() {
    if (g.pair_count < kPairsToFit || g.pairs_new < kRefitEvery) return;
    g.pairs_new = 0;
    struct Axis {
        double ym = 0, mm = 0, yy = 0, sens = 0, rest = 0;
        float error = 1.0f;
        int clear = 0;
        void solve() {
            if (mm <= 0 || yy <= 0) return;
            sens = ym / mm;
            rest = std::max(0.0, yy - sens * ym);  // the sum of (turn - sens * step)^2 at the best sens
            error = float(rest / yy);
        }
    };
    Axis side[kDelays], up[kDelays];
    float combined[kDelays];
    int best = kDelayNone;
    for (int j = 0; j < kDelays; ++j) {
        Axis& s = side[j];
        Axis& u = up[j];
        for (int i = 0; i < g.pair_count; ++i) {
            const State::Pair& p = g.pairs[i];
            s.ym += double(p.yaw) * p.mx[j];
            s.mm += double(p.mx[j]) * p.mx[j];
            s.yy += double(p.yaw) * p.yaw;
            s.clear += std::abs(p.mx[j]) >= kMinCounts;
            u.ym += double(p.pitch) * p.my[j];
            u.mm += double(p.my[j]) * p.my[j];
            u.yy += double(p.pitch) * p.pitch;
            u.clear += std::abs(p.my[j]) >= kMinCounts;
        }
        s.solve();
        u.solve();
        const double all = s.yy + u.yy;
        combined[j] = all > 0 ? float((s.mm > 0 ? s.rest : s.yy) / all + (u.mm > 0 ? u.rest : u.yy) / all) : 1.0f;
        if (combined[j] < combined[best]) best = j;
    }
    const float none = combined[kDelayNone];
    const int j = combined[best] < kDelayBetter * none ? best : kDelayNone;
    g.fit_yaw_error = side[j].error;
    g.fit_pitch_error = up[j].error;
    g.fit_side = side[j].clear;
    g.fit_up = up[j].clear;
    g.delay_error = combined[j];
    g.none_error = none;
    if (side[j].clear < kFitTurnsSide || side[j].error > kFitGood) return;
    const int was = g.delay_ms;
    g.delay_ms = kDelayLeastMs + j * kDelayStepMs;
    g.delay = int64_t(g.delay_ms) * (qpc_freq() / 1000);
    if (g.delay_ms != was)
        logf(Log::info, "camera from HSF's flow: the game turns the picture %d ms after the mouse (%.0f%% of the turns unexplained with that, %.0f%% with none)",
             g.delay_ms, 100.0f * combined[j], 100.0f * none);
    g.sens_yaw = float(side[j].sens);
    if (up[j].clear >= kFitTurnsUp && up[j].error <= kFitGoodPitch)
        g.sens_pitch = float(up[j].sens);
    else if (!g.trusted || g.loaded)
        g.sens_pitch = g.loaded && g.sens_pitch != 0.0f ? g.sens_pitch : -std::fabs(g.sens_yaw);
    if (!g.trusted || g.loaded)
        logf(Log::info, "camera from HSF's flow (the game gives none): %.5f / %.5f degrees per mouse count from %d turns (%.0f%% of the side turns unexplained), assumed vertical field of view %.0f degrees",
             g.sens_yaw, g.sens_pitch, g.pair_count, 100.0f * side[j].error, kAssumedVfov * kDegrees);
    g.trusted = true;
    g.loaded = false;
    g_trusted = true;
    save_if_changed();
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
    // The mouse step between the two markers at each candidate delay.
    static State::Pair p;
    p.yaw = yaw;
    p.pitch = pitch;
    const int64_t ms = qpc_freq() / 1000;
    bool steps = true;
    int64_t most = 0;
    for (int j = 0; j < kDelays; ++j) {
        const int64_t d = int64_t(kDelayLeastMs + j * kDelayStepMs) * ms;
        int64_t ax, ay, bx, by;
        if (!mouse_then(q0, d, ax, ay) || !mouse_then(q1, d, bx, by)) {
            steps = false;
            break;
        }
        p.mx[j] = int32_t(bx - ax);
        p.my[j] = int32_t(by - ay);
        most = std::max({most, std::llabs(bx - ax), std::llabs(by - ay)});
    }
    // With the game's delay known, the mouse that made this turn is the mouse that long before each marker.
    const int jd = delay_slot(g.delay_ms);
    const int64_t dx = steps ? p.mx[jd] : x1 - x0, dy = steps ? p.my[jd] : y1 - y0;
    // Slow-move trace (warp.cpp trace_picture): the turn the picture really made against the one the mouse says, per frame. A steady gap or one that
    // swings while the mouse moves evenly means the game smooths the mouse or turns at an uneven pace.
    if (qpc_now() < camera::g_trace_until.load())
        logf(Log::info, "trace flow frame %u: picture turned %+.4f / %+.4f degrees, the mouse %lld / %lld counts (%+.4f / %+.4f degrees at %.5f / %.5f per count), delay %d ms",
             k, yaw, pitch, (long long)dx, (long long)dy, g.sens_yaw * float(dx), g.sens_pitch * float(dy), g.sens_yaw, g.sens_pitch, g.delay_ms);
    const float px_per_degree = float(width) * 0.5f * fx_of(aspect) / kDegrees;
    // While a menu holds the camera the picture does not follow, and what it shows says nothing about the sensitivity. A turn with no mouse step at any
    // delay (a cutscene, the game's own camera moving) says nothing either.
    const float moved_px = std::max(std::fabs(yaw), std::fabs(pitch)) * px_per_degree;
    if (g.following && steps && most >= kMinCounts && moved_px >= kMeasureMinPixels && moved_px <= kMeasureMaxPixels) {
        g.pairs[g.pair_next] = p;
        g.pair_next = (g.pair_next + 1) % kPairs;
        g.pair_count = std::min(g.pair_count + 1, kPairs);
        ++g.pairs_new;
        fit();
    }
    if (!g.trusted) return;
    // Following: the turn the mouse should have made against the one the picture shows, along the same direction.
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

bool Learning() { return !g_trusted.load() && g_frame_qpc.load() && ms_since(g_frame_qpc.load()) < 500.0; }

void Frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* motion, ID3D12Resource* depth, const float scale[2], bool depth_inverted,
           uint32_t index, uint32_t width, uint32_t height) {
    g_frame_qpc = qpc_now();
    load_saved();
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
        logf(Log::info, "camera from HSF's flow: %d cameras out, %d of %d grids read, %d turns kept (%d with a clear mouse step to the side, %d up; %.0f%% / %.0f%% unexplained), "
             "%.5f / %.5f degrees per count%s, %s; game's delay %d ms (%.0f%% of the turns unexplained, %.0f%% with none)",
             g.published, g.used, g.grids, g.pair_count, g.fit_side, g.fit_up, 100.0f * g.fit_yaw_error, 100.0f * g.fit_pitch_error, g.sens_yaw, g.sens_pitch,
             !g.trusted ? " (not measured yet)" : g.loaded ? " (saved)" : "", g.following ? "follows the mouse" : "not following the mouse", g.delay_ms,
             100.0f * g.delay_error, 100.0f * g.none_error);
        g.published = g.used = g.grids = 0;
    }
}

}  // namespace hsf::reflex2::flowcam
