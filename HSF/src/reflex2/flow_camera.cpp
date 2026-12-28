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
#include "flow_fit.h"
#include "near_still.h"
#include "settings.h"
#include "turn_view.h"
#include "warp.h"

namespace hsf::reflex2::flowcam {
namespace {
std::atomic<int64_t> g_frame_qpc{0};
std::atomic<bool> g_trusted{false};  // the sensitivity is measured or loaded (Learning)

using Microsoft::WRL::ComPtr;

constexpr float kDegrees = 57.2957795f;
// The warp needs a field of view to turn degrees into pixels, and the camera's real pitch, or a turn to the side also rolls the picture. Both are measured from the
// picture (turn_view.h). The sensitivity is measured with the same field of view, so the middle of the picture turns right even before that. HSF.ini keeps the
// sensitivity as it is at 60 degrees, whatever field of view was in use.
constexpr float kViewStep = 0.08f;  // radians: the field of view in use follows the measured one in steps, as a big jump counts as a zoom (camera cut)
constexpr float kMinViewPixels = 5.0f, kMaxViewPixels = 60.0f;  // the middle moved this far: a turn worth measuring the view from
constexpr int64_t kMinCounts = 6;     // a mouse step smaller than this says too little
constexpr float kMinFollowPixels = 6.0f;  // a turn that should move the picture less than this says nothing about following
// The middle of the picture moved this many pixels at least and at most for a turn to be measured: LaunchPad's flow finds less than the real motion when it is
// large (Village at 30 FPS measured about a third too little), and a tiny one is mostly noise.
constexpr float kMeasureMinPixels = 2.0f, kMeasureMaxPixels = 80.0f;
constexpr float kNearTurnPixels = 8.0f;  // a turn this clear also tells what the camera carries from the scenery (near_still.h)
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
constexpr float kFitTrim = 0.2f;                // the share of the clear turns the fit explains worst left out (flow_fit.h)
constexpr int kFitTurnsSide = 8, kFitTurnsUp = 6;  // turns with a clear mouse step that way, for a fit to say anything about it
constexpr double kSaveEveryMs = 10000.0;
// A measurement is saved for the next session only once a later good fit, with at least this many newer turns, agrees with it this closely. BLACKTAIL
// (2026-12-20): the first fit, from 32 turns, said 0.004 degrees per count with 27% unexplained, every later fit explained the turns far worse, and the next
// session measured 0.17. Saved at once, the wrong value came back at every start until measured again.
constexpr int kConfirmNewTurns = 48;
constexpr float kConfirmShare = 0.15f;
// The right stick (2026-12-20): a turn follows how long and how far it was held (camera::stick_at, 1000 units for a full push held a millisecond), through the
// game's response curve and the ramp with which it speeds the turn up after a push. Village ramps up: fitted with no ramp and sharing the mouse's delay, the
// fit took the longest delay, which spoiled the mouse, and the warp jumped ahead at the start of each push. So the stick has a fit of its own: its own turns
// (no mouse step), its own delay, and the curve and ramp that explain them best.
constexpr int kModels = camera::kStickCurves * camera::kStickRamps;  // model = curve * kStickRamps + ramp
constexpr int64_t kStickClear = 1000;  // a stick step smaller than this says too little (a full push for 1 ms, a third of one for about 3)
constexpr int kStickPairs = 96;

struct State {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
    std::unique_ptr<frame_checks::Samples> samples;
    bool samples_ok = false, samples_failed = false;
    uint32_t submitted_index = 0;  // the frame whose grid is on the GPU
    float submitted_scale[2] = {};
    bool submitted_inverted = false;

    bool mouse_ok = false;  // the mouse's sensitivity is measured or loaded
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

    // The stick.
    bool stick_ok = false, stick_loaded = false;
    float stick_yaw = 0.0f, stick_pitch = 0.0f;  // degrees per unit of camera::stick_at; pitch 0 until measured (which way is up differs between readers)
    int model = 0, stick_delay_ms = 0;
    int64_t stick_delay = 0;
    float saved_stick_yaw = 0.0f, saved_stick_pitch = 0.0f;
    int saved_model = -1, saved_stick_delay = 0;
    int64_t stick_saved_at = 0;
    int stick_at_end = 0;  // fits refused because every good shape had its best delay at an end of the range
    float stick_error_side = 1.0f, stick_error_up = 1.0f;
    int stick_side = 0, stick_up = 0;
    struct StickPair { float yaw, pitch; int32_t sx[kModels][kDelays], sy[kModels][kDelays]; };
    StickPair stick_pairs[kStickPairs] = {};
    int stick_count = 0, stick_next = 0, stick_new = 0;
    bool have_stick = false;
    int stick_model_used = -1;
    int64_t last_sx = 0, last_sy = 0;
    float cam_yaw = 0.0f, cam_pitch = 0.0f;  // radians
    int64_t log_at = 0;

    // A turn the picture showed (degrees) and the mouse step at each candidate delay before the frame's input marker and the one before. The steps are read
    // when the turn is measured: the mouse history reaches back about two seconds, and turns come slowly while the player looks around a little.
    struct Pair { float yaw, pitch; int32_t mx[kDelays], my[kDelays]; };
    Pair pairs[kPairs] = {};
    int pair_count = 0, pair_next = 0, pairs_new = 0;
    int64_t turns_seen = 0;           // mouse turns kept this session, all told
    float candidate_yaw = 0.0f;       // the good fit waiting for a later one to agree before it is saved
    int64_t candidate_turns = 0;      // turns_seen when it was made
    bool confirmed = false;           // a later good fit agreed: this session's fits are saved
    int64_t delay = 0;        // qpc ticks: the camera of a frame is the mouse this long before its input marker
    int delay_ms = 0;
    float delay_error = 0.0f, none_error = 0.0f;  // the rest of the error with that delay and with none, as a share of the turns (squared)
    int64_t mixed = 0;  // turns with both inputs moving: neither fit takes them
    int published = 0, no_marker = 0, grids = 0, used = 0;
    // Why grids were not read, since the last log line: no motion or depth this frame, the last grid still on the GPU, no Reflex input marker for its frame
    // or the one before, too few points with depth in the middle of the picture.
    int no_input = 0, busy = 0, no_ref = 0, flat = 0;
    uint32_t last_depth = 0, last_middle = 0, last_far = 0;  // the last grid with too few points: points with depth, in the middle, far ones there
    float depth_low = 0.0f, depth_high = 0.0f;               // ... and the depth values its points had
    float motion_most[2] = {};                               // ... and its biggest motion, across and up, as read (before any scale)
    bool logged_areas = false;
    ViewBook view;             // the field of view and the pitch, from the picture
    float tan_half = ViewBook::kStartTan;  // the field of view in use: tan of half the vertical one
    struct Added { uint32_t index = 0; float pitch = 0.0f; } added[16];  // what the mouse had added up to at a frame (cam_pitch)
    float saved_view = 0.0f;   // degrees
    int view_solved = 0, view_tried = 0;
    float view_fits = 0.0f;    // the share of the points the last solved turn explained
    NearStill near_still;      // what turns with the camera
    float near_limit = 0.0f;   // ... is nearer than this
};
State g;

float vfov_now() { return 2.0f * std::atan(g.tan_half); }
float fx_of(float aspect) { return 1.0f / (g.tan_half * aspect); }
float fy_of() { return 1.0f / g.tan_half; }
float at_60() { return ViewBook::kStartTan / g.tan_half; }  // a sensitivity in use times this is the one at 60 degrees

// What the mouse had added up to at a frame; false when it is too long ago.
bool added_at(uint32_t index, float& pitch) {
    const State::Added& a = g.added[index % 16];
    if (a.index != index) return false;
    pitch = a.pitch;
    return true;
}

// The field of view in use one step towards the measured one. Everything measured in degrees goes along: the same pixels are more or fewer degrees now.
void follow_view() {
    const float now = vfov_now(), want = 2.0f * std::atan(g.view.tan_half());
    if (std::fabs(want - now) < 1e-4f) return;
    const float t = std::tan(0.5f * std::clamp(want, now - kViewStep, now + kViewStep)), by = t / g.tan_half;
    g.tan_half = t;
    g.sens_yaw *= by, g.sens_pitch *= by, g.candidate_yaw *= by;
    g.stick_yaw *= by, g.stick_pitch *= by;
    for (int i = 0; i < g.pair_count; ++i) g.pairs[i].yaw *= by, g.pairs[i].pitch *= by;
    for (int i = 0; i < g.stick_count; ++i) g.stick_pairs[i].yaw *= by, g.stick_pairs[i].pitch *= by;
}

// A turn the picture showed, `px` pixels in the middle: what it says about the field of view and the pitch.
void look_at_view(const float* grid, uint32_t k, uint32_t width, uint32_t height, float px) {
    if (px < kMinViewPixels || px > kMaxViewPixels || !height) return;
    float now, before;
    if (!added_at(k, now) || !added_at(k - 1, before)) return;
    static ::hsf::camera::Sample all[::hsf::camera::SAMPLES];
    static TurnPoint points[::hsf::camera::SAMPLES];
    const uint32_t n = ::hsf::camera::MakeSamples(grid, g.submitted_scale, all);
    const float aspect = float(width) / float(height), pixel = 2.0f / float(height);
    int m = 0;
    for (uint32_t i = 0; i < n; i += 2)  // half of them say enough, at half the cost
        points[m++] = {all[i].x * aspect, all[i].y, (all[i].to_x - all[i].x) * aspect, all[i].to_y - all[i].y, g.submitted_inverted ? all[i].depth : 1.0f - all[i].depth};
    const float t = g.view.tan_half();
    const TurnView v = SolveTurn(points, m, t * t, pixel);
    ++g.view_tried;
    g.view_solved += v.ok;
    g.view_fits = v.fits;
    g.view.Turn(v, 0.5f * (now + before), pixel);
}

// How far the middle of the picture moved between the grid's frame and the one before it, as a turn: degrees to the right and up. The far half of the middle
// only, where the camera's own movement shows least. False when the middle has too few points with depth.
// What the last middle_turn found, for the log when it found too little.
struct Why { uint32_t points = 0, middle = 0, far_points = 0; } g_why;

bool middle_turn(const float* grid, const float scale[2], bool inverted, float aspect, float& yaw, float& pitch) {
    static ::hsf::camera::Sample all[::hsf::camera::SAMPLES];
    const uint32_t n = ::hsf::camera::MakeSamples(grid, scale, all);
    static ::hsf::camera::Sample mid[::hsf::camera::SAMPLES];
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (std::fabs(all[i].x) < 0.4f && std::fabs(all[i].y) < 0.4f) mid[m++] = all[i];
    g_why.points = n;
    g_why.middle = m;
    g_why.far_points = 0;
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
    g_why.far_points = k;
    if (k < 20) return false;
    std::nth_element(dx, dx + k / 2, dx + k);
    std::nth_element(dy, dy + k / 2, dy + k);
    // A point in the middle now was this far to the side in the frame before: the camera turned that way since.
    yaw = std::atan(dx[k / 2] / fx_of(aspect)) * kDegrees;
    pitch = std::atan(dy[k / 2] / fy_of()) * kDegrees;
    return true;
}

// The mouse at the time `at`, the game's delay before it; false where the history does not reach.
// As the game counted it, with what Draw ahead lent it: the picture follows that.
bool mouse_then(int64_t at, int64_t delay, int64_t& x, int64_t& y) {
    if (!camera::mouse_at(at - delay, x, y)) return false;
    x += camera::lead_at(at - delay);
    return true;
}

int delay_slot(int ms) { return std::clamp((ms - kDelayLeastMs) / kDelayStepMs, 0, kDelays - 1); }

// This game's measurement from an earlier session (HSF.ini, written by save_if_changed), once: the warp then works from the first frame, and the fit keeps
// checking it and replaces it once it has measured again (the player may have changed the game's mouse sensitivity since).
void load_saved() {
    if (g.load_tried) return;
    g.load_tried = true;
    if (const float view = load_flow_view(); view >= 25.0f && view <= 110.0f) {
        g.saved_view = view;
        g.tan_half = std::tan(0.5f * view / kDegrees);
        g.view.Start(g.tan_half);
        logf(Log::info, "camera from HSF's flow: this game's saved vertical field of view, %.1f degrees (measured again while you play)", view);
    }
    float syaw = 0.0f, spitch = 0.0f;
    int model = 0, sdelay = 0;
    const bool have_saved_stick = load_flow_stick(syaw, spitch, model, sdelay);
    // Builds up to 0.13 saved fits that had run out of room (Village: the steepest curve, the slowest ramp and the longest delay), and used them at every start.
    if (have_saved_stick && (model == kModels - 1 || flowfit::AtEnd(delay_slot(sdelay), kDelays) || (spitch != 0.0f && !flowfit::SaneRatio(syaw, spitch)))) {
        logf(Log::info, "camera from HSF's flow: this game's saved controller measurement (%.6f / %.6f degrees per stick unit, curve %d, ramp %d ms, delay %d ms) cannot be right "
             "and is left out: measured again while you play", syaw, spitch, model / camera::kStickRamps + 1, camera::kStickRampMs[model % camera::kStickRamps], sdelay);
    } else if (have_saved_stick) {
        syaw /= at_60(), spitch /= at_60();
        g.stick_yaw = g.saved_stick_yaw = syaw;
        g.stick_pitch = g.saved_stick_pitch = spitch;
        g.model = g.saved_model = model;
        g.stick_delay_ms = g.saved_stick_delay = kDelayLeastMs + delay_slot(sdelay) * kDelayStepMs;
        g.stick_delay = int64_t(g.stick_delay_ms) * (qpc_freq() / 1000);
        g.stick_ok = g.stick_loaded = true;
        g_trusted = true;
        logf(Log::info, "camera from HSF's flow: this game's saved controller measurement, %.6f / %.6f degrees per stick unit, curve %d, ramp %d ms, delay %d ms",
             syaw, spitch, model / camera::kStickRamps + 1, camera::kStickRampMs[model % camera::kStickRamps], g.stick_delay_ms);
    }
    float yaw = 0.0f, pitch = 0.0f;
    int delay_ms = 0;
    if (!load_flow_camera(yaw, pitch, delay_ms)) return;
    if (flowfit::AtEnd(delay_slot(delay_ms), kDelays) || !flowfit::SaneRatio(yaw, pitch)) {
        logf(Log::info, "camera from HSF's flow: this game's saved measurement (%.5f / %.5f degrees per mouse count, delay %d ms) cannot be right and is left out: measured "
             "again while you play", yaw, pitch, delay_ms);
        return;
    }
    yaw /= at_60(), pitch /= at_60();
    g.sens_yaw = yaw;
    g.sens_pitch = pitch;
    g.delay_ms = kDelayLeastMs + delay_slot(delay_ms) * kDelayStepMs;
    g.delay = int64_t(g.delay_ms) * (qpc_freq() / 1000);
    g.saved_yaw = yaw;
    g.saved_pitch = pitch;
    g.saved_delay = g.delay_ms;
    g.mouse_ok = g.loaded = true;
    g_trusted = true;
    logf(Log::info, "camera from HSF's flow: this game's saved measurement, %.5f / %.5f degrees per mouse count, the game's delay %d ms (measured again while you play)",
         yaw, pitch, g.delay_ms);
}

// Writes the measurement to HSF.ini when it changed, at most every ten seconds: the next session of this game starts with it and needs no measuring.
void save_stick_if_changed() {
    if (!g.stick_ok || g.stick_loaded) return;
    const bool changed = std::fabs(g.stick_yaw - g.saved_stick_yaw) > 0.05f * std::fabs(g.stick_yaw) ||
                         std::fabs(g.stick_pitch - g.saved_stick_pitch) > 0.05f * std::fabs(g.stick_pitch) || g.model != g.saved_model ||
                         std::abs(g.stick_delay_ms - g.saved_stick_delay) >= 4;
    if (!changed || (g.stick_saved_at && ms_since(g.stick_saved_at) < kSaveEveryMs)) return;
    save_flow_stick(g.stick_yaw * at_60(), g.stick_pitch * at_60(), g.model, g.stick_delay_ms);
    g.saved_stick_yaw = g.stick_yaw;
    g.saved_stick_pitch = g.stick_pitch;
    g.saved_model = g.model;
    g.saved_stick_delay = g.stick_delay_ms;
    g.stick_saved_at = qpc_now();
}

void save_if_changed() {
    if (!g.mouse_ok || g.loaded) return;
    // Good enough for now, but not to start the next session with.
    if (flowfit::AtEnd(delay_slot(g.delay_ms), kDelays) || !flowfit::SaneRatio(g.sens_yaw, g.sens_pitch)) return;
    const bool changed = std::fabs(g.sens_yaw - g.saved_yaw) > 0.03f * std::fabs(g.sens_yaw) || std::fabs(g.sens_pitch - g.saved_pitch) > 0.03f * std::fabs(g.sens_pitch) ||
                         std::abs(g.delay_ms - g.saved_delay) >= 4;
    if (!changed || (g.saved_at && ms_since(g.saved_at) < kSaveEveryMs)) return;
    save_flow_camera(g.sens_yaw * at_60(), g.sens_pitch * at_60(), g.delay_ms);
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
    using flowfit::AxisFit;
    AxisFit side[kDelays], up[kDelays];
    float combined[kDelays];
    int best = kDelayNone;
    float yaws[kPairs], pitches[kPairs];
    int32_t mx[kPairs], my[kPairs];
    for (int i = 0; i < g.pair_count; ++i) yaws[i] = g.pairs[i].yaw, pitches[i] = g.pairs[i].pitch;
    for (int j = 0; j < kDelays; ++j) {
        for (int i = 0; i < g.pair_count; ++i) mx[i] = g.pairs[i].mx[j], my[i] = g.pairs[i].my[j];
        const AxisFit& s = side[j] = flowfit::Fit(yaws, mx, g.pair_count, kMinCounts, kFitTrim);
        const AxisFit& u = up[j] = flowfit::Fit(pitches, my, g.pair_count, kMinCounts, kFitTrim);
        const double all = s.yy + u.yy;
        combined[j] = all > 0 ? float((s.rest + u.rest) / all) : 1.0f;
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
    if (up[j].clear >= kFitTurnsUp && up[j].error <= kFitGoodPitch && flowfit::SaneRatio(side[j].sens, up[j].sens))
        g.sens_pitch = float(up[j].sens);
    else if (!g.mouse_ok || g.loaded)
        g.sens_pitch = g.loaded && g.sens_pitch != 0.0f ? g.sens_pitch : -std::fabs(g.sens_yaw);
    if (!g.mouse_ok || g.loaded)
        logf(Log::info, "camera from HSF's flow (the game gives none): %.5f / %.5f degrees per mouse count from %d turns (%.0f%% of the side turns unexplained), vertical field of view %.0f degrees (%s)",
             g.sens_yaw, g.sens_pitch, g.pair_count, 100.0f * side[j].error, vfov_now() * kDegrees, g.view.view_ok() ? "measured" : g.saved_view > 0.0f ? "saved" : "not measured yet");
    g.mouse_ok = true;
    g.loaded = false;
    g_trusted = true;
    if (!g.confirmed) {
        // Used at once, saved only once a later good fit on newer turns agrees.
        if (g.candidate_yaw == 0.0f) {
            g.candidate_yaw = g.sens_yaw;
            g.candidate_turns = g.turns_seen;
            logf(Log::info, "camera from HSF's flow: %.5f degrees per mouse count is used now, and saved for the next time once a later measurement agrees", g.sens_yaw);
            return;
        }
        if (g.turns_seen - g.candidate_turns < kConfirmNewTurns) return;
        if (std::fabs(g.sens_yaw - g.candidate_yaw) > kConfirmShare * std::fabs(g.candidate_yaw)) {
            logf(Log::info, "camera from HSF's flow: a later measurement, %.5f degrees per mouse count, does not agree with %.5f, so neither is saved yet", g.sens_yaw,
                 g.candidate_yaw);
            g.candidate_yaw = g.sens_yaw;
            g.candidate_turns = g.turns_seen;
            return;
        }
        g.confirmed = true;
        logf(Log::info, "camera from HSF's flow: %.5f degrees per mouse count agrees with the earlier %.5f, saved for the next time", g.sens_yaw, g.candidate_yaw);
    }
    save_if_changed();
}

// The stick's own turns against its steps at each delay and model, per axis (flow_fit.h FitModels); keeps the delay and model that explain them best. Sets the
// stick's sensitivity when the side turns are explained well; the up and down one only once measured.
void fit_stick() {
    if (g.stick_count < kPairsToFit || g.stick_new < kRefitEvery) return;
    g.stick_new = 0;
    float yaws[kStickPairs], pitches[kStickPairs];
    for (int i = 0; i < g.stick_count; ++i) yaws[i] = g.stick_pairs[i].yaw, pitches[i] = g.stick_pairs[i].pitch;
    const bool known = g.stick_ok;
    const flowfit::ModelFit f = flowfit::FitModels(yaws, pitches, g.stick_count, kModels, kDelays, kModels - 1, kStickClear, kFitTrim, known ? g.model : -1,
                                                   known ? delay_slot(g.stick_delay_ms) : -1, [](int i, bool vertical, int m, int j) {
                                                       const State::StickPair& p = g.stick_pairs[i];
                                                       return vertical ? p.sy[m][j] : p.sx[m][j];
                                                   });
    g.stick_error_side = f.side.error;
    g.stick_error_up = f.up.error;
    g.stick_side = f.side.clear;
    g.stick_up = f.up.clear;
    if (!f.ok) {
        ++g.stick_at_end;
        return;
    }
    if (f.side.clear < kFitTurnsSide || f.side.error > kFitGood || f.side.sens == 0.0) return;
    const int delay_ms = kDelayLeastMs + f.delay * kDelayStepMs;
    const bool news = !g.stick_ok || g.stick_loaded || f.model != g.model || std::abs(delay_ms - g.stick_delay_ms) >= 6 ||
                      std::fabs(f.side.sens - g.stick_yaw) > 0.15 * std::fabs(g.stick_yaw);
    g.stick_yaw = float(f.side.sens);
    if (f.up.clear >= kFitTurnsUp && f.up.error <= kFitGoodPitch && flowfit::SaneRatio(f.side.sens, f.up.sens))
        g.stick_pitch = float(f.up.sens);
    else if (g.stick_pitch != 0.0f && !flowfit::SaneRatio(g.stick_yaw, g.stick_pitch))
        g.stick_pitch = 0.0f;
    g.model = f.model;
    g.stick_delay_ms = delay_ms;
    g.stick_delay = int64_t(g.stick_delay_ms) * (qpc_freq() / 1000);
    if (news)
        logf(Log::info, "camera from HSF's flow: controller %.6f / %.6f degrees per stick unit, curve %d, ramp %d ms, delay %d ms, from %d turns (%.0f%% / %.0f%% unexplained)",
             g.stick_yaw, g.stick_pitch, f.model / camera::kStickRamps + 1, camera::kStickRampMs[f.model % camera::kStickRamps], g.stick_delay_ms, g.stick_count,
             100.0f * f.side.error, 100.0f * f.up.error);
    g.stick_ok = true;
    g.stick_loaded = false;
    g_trusted = true;
    save_stick_if_changed();
}

void judge_grid(const float* grid, uint32_t width, uint32_t height) {
    ++g.grids;
    const uint32_t k = g.submitted_index;
    int64_t x1, y1, q1, x0, y0, q0;
    if (!k || !hooks::frame_ref(k, x1, y1, q1) || !hooks::frame_ref(k - 1, x0, y0, q0)) {
        ++g.no_ref;
        return;
    }
    const float aspect = height ? float(width) / float(height) : 16.0f / 9.0f;
    float yaw, pitch;
    if (!middle_turn(grid, g.submitted_scale, g.submitted_inverted, aspect, yaw, pitch)) {
        ++g.flat;
        g.last_depth = g_why.points;
        g.last_middle = g_why.middle;
        g.last_far = g_why.far_points;
        // The raw depth of the grid's points, sky and all: all 0 or all 1 means an empty depth texture.
        float lo = 1e30f, hi = -1e30f;
        for (uint32_t i = 0; i < ::hsf::camera::SAMPLES; ++i) lo = std::min(lo, grid[4 * i + 2]), hi = std::max(hi, grid[4 * i + 2]);
        g.depth_low = lo;
        g.depth_high = hi;
        g.motion_most[0] = g.motion_most[1] = 0.0f;
        for (uint32_t i = 0; i < ::hsf::camera::SAMPLES; ++i)
            g.motion_most[0] = std::max(g.motion_most[0], std::fabs(grid[4 * i])), g.motion_most[1] = std::max(g.motion_most[1], std::fabs(grid[4 * i + 1]));
        return;
    }
    ++g.used;
    // How far the middle moved, before the next line turns the side turn into the camera's own: looking up or down, it moves the middle less.
    const float moved_px = std::max(std::fabs(yaw), std::fabs(pitch)) * float(width) * 0.5f * fx_of(aspect) / kDegrees;
    const float side = yaw;
    if (float added; g.view.pitch_ok() && added_at(k, added)) yaw /= std::max(0.3f, std::cos(g.view.Pitch(added)));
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
    // The stick's steps the same way, through each model (0 where no controller was read). Its most through the gentlest model, which gives the biggest numbers.
    static State::StickPair sp;
    sp.yaw = yaw;
    sp.pitch = pitch;
    int64_t stick_most = 0;
    for (int m = 0; m < kModels; ++m)
        for (int j = 0; j < kDelays; ++j) {
            const int64_t d = int64_t(kDelayLeastMs + j * kDelayStepMs) * ms;
            int64_t ax = 0, ay = 0, bx = 0, by = 0;
            const int c = m / camera::kStickRamps, r = m % camera::kStickRamps;
            const bool ok = camera::stick_at(c, r, q0 - d, ax, ay) && camera::stick_at(c, r, q1 - d, bx, by);
            sp.sx[m][j] = ok ? int32_t(std::clamp<int64_t>(bx - ax, INT32_MIN, INT32_MAX)) : 0;
            sp.sy[m][j] = ok ? int32_t(std::clamp<int64_t>(by - ay, INT32_MIN, INT32_MAX)) : 0;
            if (m == 0) stick_most = std::max({stick_most, std::llabs(int64_t(sp.sx[m][j])), std::llabs(int64_t(sp.sy[m][j]))});
        }
    const int js = delay_slot(g.stick_delay_ms);
    const int64_t sdx = sp.sx[g.model][js], sdy = sp.sy[g.model][js];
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
    const bool mouse_moved = most >= kMinCounts, stick_moved = stick_most >= kStickClear;
    if (g.following && steps && (mouse_moved || stick_moved) && moved_px >= kMeasureMinPixels && moved_px <= kMeasureMaxPixels) {
        look_at_view(grid, k, width, height, moved_px);
        if (moved_px >= kNearTurnPixels) {
            static ::hsf::camera::Sample all[::hsf::camera::SAMPLES];
            const uint32_t n = ::hsf::camera::MakeSamples(grid, g.submitted_scale, all);
            const float half_w = 0.5f * float(width), half_h = 0.5f * float(height);
            const float tx = std::tan(side / kDegrees) * fx_of(aspect) * half_w, ty = std::tan(pitch / kDegrees) * fy_of() * half_h;
            g.near_still.Turn();
            for (uint32_t i = 0; i < n; ++i)
                g.near_still.Point(NearStill::Distance(all[i].depth, g.submitted_inverted), (all[i].to_x - all[i].x) * half_w, (all[i].to_y - all[i].y) * half_h, tx, ty);
            g.near_limit = g.near_still.Limit();
        }
        if (mouse_moved && stick_moved) {
            ++g.mixed;
        } else if (mouse_moved) {
            g.pairs[g.pair_next] = p;
            g.pair_next = (g.pair_next + 1) % kPairs;
            g.pair_count = std::min(g.pair_count + 1, kPairs);
            ++g.pairs_new;
            ++g.turns_seen;
            fit();
        } else {
            g.stick_pairs[g.stick_next] = sp;
            g.stick_next = (g.stick_next + 1) % kStickPairs;
            g.stick_count = std::min(g.stick_count + 1, kStickPairs);
            ++g.stick_new;
            fit_stick();
        }
    }
    if (!g.mouse_ok && !g.stick_ok) return;
    // Following: the turn the mouse should have made against the one the picture shows, along the same direction.
    float ex = 0.0f, ey = 0.0f;
    if (g.mouse_ok) ex += g.sens_yaw * float(dx), ey += g.sens_pitch * float(dy);
    if (g.stick_ok) ex += g.stick_yaw * float(sdx), ey += g.stick_pitch * float(sdy);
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
    if (!g.delay) x += camera::lead_at(qpc);
    if (g.delay) {
        int64_t dx, dy;
        if (mouse_then(qpc, g.delay, dx, dy)) x = dx, y = dy;
    }
    if (!g.have_last) {
        g.have_last = true;
        g.last_x = x;
        g.last_y = y;
    }
    // The stick through the game's curve and ramp, its own delay before the marker.
    int64_t stick_x = 0, stick_y = 0;
    const bool stick = camera::stick_at(g.model / camera::kStickRamps, g.model % camera::kStickRamps, qpc - g.stick_delay, stick_x, stick_y);
    if (stick && (!g.have_stick || g.stick_model_used != g.model)) {
        g.have_stick = true;
        g.stick_model_used = g.model;
        g.last_sx = stick_x;
        g.last_sy = stick_y;
    }
    if (g.following && (g.mouse_ok || g.stick_ok)) {
        float turn_yaw = 0.0f, turn_pitch = 0.0f;
        if (g.mouse_ok) turn_yaw += g.sens_yaw * float(x - g.last_x), turn_pitch += g.sens_pitch * float(y - g.last_y);
        if (g.stick_ok && stick) turn_yaw += g.stick_yaw * float(stick_x - g.last_sx), turn_pitch += g.stick_pitch * float(stick_y - g.last_sy);
        g.cam_yaw += turn_yaw / kDegrees;
        g.cam_pitch = std::clamp(g.cam_pitch + turn_pitch / kDegrees, -1.45f, 1.45f);
        g.cam_yaw = std::remainder(g.cam_yaw, 6.28318531f);
    }
    g.added[index % 16] = {index, g.cam_pitch};
    g.last_x = x;
    g.last_y = y;
    if (stick) {
        g.last_sx = stick_x;
        g.last_sy = stick_y;
    }
    if (!g.mouse_ok && !g.stick_ok) return;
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
    c.vfov = vfov_now();
    c.aspect = height ? float(width) / float(height) : 16.0f / 9.0f;
    c.pitch = g.cam_pitch;
    c.level_known = true;
    c.level = g.view.Pitch(g.cam_pitch);
    c.up_axis = 1;
    c.inverted = inverted ? 1 : 0;
    c.input_delay = g.delay;
    // The near plane is a guess, which only sets the scale: the warp turns the picture without moving the eye, so nothing else depends on it (near_still.h).
    c.near_dist = NearStill::kNear;
    c.lin_a = inverted ? 0.0f : 1.0f;
    c.lin_b = NearStill::kNear;
    c.depth_ok = true;
    c.near_still = g.near_limit;
    camera::on_constants(c);
    ++g.published;
}

}  // namespace

bool Learning() { return !g_trusted.load() && g_frame_qpc.load() && ms_since(g_frame_qpc.load()) < 500.0; }

void Frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* motion, ID3D12Resource* depth, const float scale[2], bool depth_inverted,
           uint32_t index, uint32_t width, uint32_t height, const uint32_t area[4]) {
    g_frame_qpc = qpc_now();
    load_saved();
    follow_view();
    // Last frame's grid first: it is for an earlier frame and only teaches the sensitivity and whether the picture follows the mouse.
    const float* grid = nullptr;
    if (g.samples_ok && g.samples->Take(grid)) judge_grid(grid, width, height);

    publish(index, depth_inverted, width, height);

    if (!motion || !depth) ++g.no_input;
    if (motion && depth && device && queue && !g.samples_failed) {
        const D3D12_RESOURCE_DESC md = motion->GetDesc(), dd = depth->GetDesc();
        // Each texture read over its own part: the part in use where it fits inside the texture (padded textures, dynamic resolution), else the whole of it.
        // Motion and depth of different sizes (the game's DLSS vectors at the output's size and its depth at the render size, LaunchPad's flow with the
        // game's smaller depth) are then read at the same spot of the picture.
        const bool has_area = area && area[2] && area[3];
        const auto pick = [&](const D3D12_RESOURCE_DESC& d, UINT out[4]) {
            if (has_area && area[0] + area[2] <= d.Width && area[1] + area[3] <= d.Height) {
                for (int i = 0; i < 4; ++i) out[i] = area[i];
            } else {
                out[0] = out[1] = 0;
                out[2] = UINT(d.Width);
                out[3] = d.Height;
            }
        };
        UINT motion_area[4], depth_area[4];
        pick(md, motion_area);
        pick(dd, depth_area);
        if (!g.logged_areas) {
            g.logged_areas = true;
            logf(Log::info, "camera from HSF's flow: motion %llux%u (read at %u,%u %ux%u), depth %llux%u (read at %u,%u %ux%u)%s", (unsigned long long)md.Width, md.Height,
                 motion_area[0], motion_area[1], motion_area[2], motion_area[3], (unsigned long long)dd.Width, dd.Height, depth_area[0], depth_area[1], depth_area[2],
                 depth_area[3], md.Width == dd.Width && md.Height == dd.Height ? "" : ": sizes differ, the depth is read at the same spot of the picture");
        }
        {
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
            if (g.samples_ok && g.samples->Submit(motion, depth, motion_area, depth_area)) {
                g.submitted_index = index;
                g.submitted_scale[0] = scale[0];
                g.submitted_scale[1] = scale[1];
                g.submitted_inverted = depth_inverted;
            } else if (g.samples_ok) {
                ++g.busy;
            }
        }
    }

    if (ms_since(g.log_at) > 10000.0) {
        g.log_at = qpc_now();
        logf(Log::info, "camera from HSF's flow: %d cameras out, %d of %d grids read, %d turns kept (%d with a clear mouse step to the side, %d up; %.0f%% / %.0f%% unexplained), "
             "%.5f / %.5f degrees per count%s, %s; game's delay %d ms (%.0f%% of the turns unexplained, %.0f%% with none)",
             g.published, g.used, g.grids, g.pair_count, g.fit_side, g.fit_up, 100.0f * g.fit_yaw_error, 100.0f * g.fit_pitch_error, g.sens_yaw, g.sens_pitch,
             !g.mouse_ok ? " (not measured yet)" : g.loaded ? " (saved)" : "", g.following ? "follows the mouse" : "not following the mouse", g.delay_ms,
             100.0f * g.delay_error, 100.0f * g.none_error);
        {
            const float level = g.view.Pitch(g.cam_pitch) * kDegrees, old = g.cam_pitch * kDegrees;
            logf(Log::info, "camera from HSF's flow, the view: vertical field of view %.1f degrees (%s, %d turns), the camera looks %.1f degrees up (%s, %d turns; the mouse "
                 "alone adds up to %.1f); %d of %d turns could be read, the last one explained %.0f%% of its points", vfov_now() * kDegrees,
                 g.view.view_ok() ? "measured" : g.saved_view > 0.0f ? "saved" : "not measured yet", g.view.view_turns(), level,
                 g.view.pitch_ok() ? "measured" : "not measured yet: no roll", g.view.pitch_turns(), old, g.view_solved, g.view_tried, 100.0f * g.view_fits);
            g.view_solved = g.view_tried = 0;
            if (g.view.view_ok() && std::fabs(vfov_now() * kDegrees - g.saved_view) > 1.5f) {
                g.saved_view = vfov_now() * kDegrees;
                save_flow_view(g.saved_view);
            }
        }
        logf(Log::info, "camera from HSF's flow, controller: %d turns kept (%d with a clear stick step to the side, %d up; %.0f%% / %.0f%% unexplained), %lld with both inputs, "
             "%.6f / %.6f degrees per stick unit, curve %d, ramp %d ms, delay %d ms%s, %d fits refused at the end of the range",
             g.stick_count, g.stick_side, g.stick_up, 100.0f * g.stick_error_side, 100.0f * g.stick_error_up, (long long)g.mixed, g.stick_yaw, g.stick_pitch,
             g.model / camera::kStickRamps + 1, camera::kStickRampMs[g.model % camera::kStickRamps], g.stick_delay_ms,
             !g.stick_ok ? " (not measured yet)" : g.stick_loaded ? " (saved)" : "", g.stick_at_end);
        logf(Log::info, "camera from HSF's flow: from %d clear turns, %s%.2f (near plane taken as %.2f)", g.near_still.turns(),
             g.near_limit > 0.0f ? "what is nearer than this turns with the camera (hands, weapon) and is kept where it is: " : "nothing near turns with the camera, limit ",
             g.near_limit, NearStill::kNear);
        logf(Log::info, "camera from HSF's flow, grids: %d frames without motion or depth, %d with the last grid still on the GPU, %d without a Reflex input marker "
             "for the frame or the one before (%llu markers from outside Streamline left out), %d with too few points in the middle",
             g.no_input, g.busy, g.no_ref, (unsigned long long)hooks::g_info.foreign_input_markers.load(), g.flat);
        if (g.flat)
            logf(Log::info, "camera from HSF's flow, the last grid with too few points: %u of %u points with depth between its ends, %u in the middle (40 needed), %u far ones "
                 "there (20 needed); depth %.6f to %.6f; biggest motion %.6f across, %.6f up", g.last_depth, ::hsf::camera::SAMPLES, g.last_middle, g.last_far, g.depth_low, g.depth_high,
                 g.motion_most[0], g.motion_most[1]);
        g.published = g.used = g.grids = 0;
        g.no_input = g.busy = g.no_ref = g.flat = 0;
    }
}

}  // namespace hsf::reflex2::flowcam
