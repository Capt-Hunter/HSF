// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.
#include "camera.h"
#include "camera_input.h"
#include "feed.h"
#include "mouse.h"
#include "settings.h"
#include "turn_model.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#ifndef VK_W
#include <winuser.h>
#endif

namespace hsf::reflex2::camera {

namespace {

constexpr int kFrames = 16;   // recent frames' cameras
constexpr int kPivots = 25;   // recent pivot measurements (their median is the estimate)
constexpr int kRatios = 31;   // recent sensitivity measurements (their median is the estimate)
constexpr int kMouse = 2048;  // mouse history: about two seconds at the late-latch thread's 1 kHz
constexpr double kDegrees = 57.29577951308232;
constexpr float kCut = 0.4f;  // radians: a larger change between two frames is a camera cut, not a turn
constexpr float kFlickDot = 0.5f;  // cosine of 60 degrees: up to here it can still be a fast turn (is_flick)

using input::Step;

// A stretch of consecutive frames in which the camera followed the mouse: its turn per count is one
// sensitivity measurement (a few frames long, so that a camera that eases after the mouse still counts).
struct Stretch {
    int frames = 0;
    int64_t start = 0;
    double yaw = 0.0, pitch = 0.0;  // degrees (yaw to the right, pitch up)
    double dx = 0.0, dy = 0.0;      // mouse counts (right, down)
    double travel_x = 0.0, travel_y = 0.0;
};

struct Ratios {
    float v[kRatios] = {};
    int n = 0, next = 0;
};

std::mutex g_mutex;  // everything below that is not atomic
FrameCam g_frames[kFrames];
int g_next = 0;
FrameCam g_prev;
int64_t g_prev_x = 0, g_prev_y = 0;
bool g_prev_marker = false;
input::FollowState g_response;  // Reflex2Warp v0.7.1
float g_pivots[kPivots] = {};
int g_pivot_count = 0, g_pivot_next = 0;
Stretch g_stretch;
Ratios g_yaw_ratios, g_pitch_ratios;

std::atomic<int64_t> g_last_qpc{0};
std::atomic<int64_t> g_last_input_qpc{0};  // gamepad or movement-key activity only
std::atomic<int> g_follow{-1};

// HSF.log tells once which way each kind of controller comes in.
void log_pad(int kind) {
    static bool told[4] = {};
    if (kind < 0 || kind > 3 || told[kind]) return;
    told[kind] = true;
    static const char* const names[] = {"through XInput (Xbox, Steam Input or a virtual Xbox pad)", "read directly (neither PlayStation nor Switch)", "read directly (PlayStation)",
                                        "read directly (Switch Pro)"};
    logf(Log::info, "controller: sticks in use, %s", names[kind]);
}

// The XInput pad whose stick was last in use, for record_stick.
std::atomic<int> g_pad_slot{-1};
std::atomic<int64_t> g_pad_qpc{0};

struct XPad {
    uint16_t buttons;
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
};
struct XState {
    uint32_t packet;
    XPad pad;
};
using XGetState = uint32_t(WINAPI*)(uint32_t, XState*);
XGetState xinput() {
    static const XGetState get = [] {
        for (const wchar_t* name : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
            HMODULE m = LoadLibraryW(name);
            if (!m) continue;
            auto fn = reinterpret_cast<XGetState>(GetProcAddress(m, "XInputGetState"));
            if (fn) return fn;
        }
        return static_cast<XGetState>(nullptr);
    }();
    return get;
}

// A controller supplies camera motion while the mouse rests (a gamepad). Poll XInput directly so an idle pad
// does not make a scripted cutscene camera look like player input. A pad outside XInput comes from the mouse reader.
bool gamepad_active() {
    int kind = 0;
    if (g_input.pad_active(kind)) {
        log_pad(kind);
        return true;
    }
    const XGetState get = xinput();
    if (!get) return false;
    // A held stick can keep the same packet number for seconds. Read its value every frame.
    // Avoid querying empty slots at render frequency.
    static int64_t retry[4] = {};
    const int64_t now = qpc_now();
    for (uint32_t i = 0; i < 4; ++i) {
        if (now < retry[i]) continue;
        XState s{};
        if (get(i, &s) != 0) {
            retry[i] = now + qpc_freq();
            continue;
        }
        const XPad& p = s.pad;
        if (input::stick_active(p.lx, p.ly, p.rx, p.ry)) {
            log_pad(0);
            g_pad_slot = int(i);
            g_pad_qpc = now;
            return true;
        }
    }
    return false;
}

bool movement_key_active() {
    static const int keys[] = {'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
    for (int k : keys)
        if (GetAsyncKeyState(k) & 0x8000) return true;
    return false;
}
std::atomic<float> g_pivot{0.0f};
std::atomic<int> g_pivot_samples{0};
std::atomic<float> g_sens_yaw{0.0f}, g_sens_pitch{0.0f};
std::atomic<int> g_sens_yaw_n{0}, g_sens_pitch_n{0};

struct MouseSample {
    int64_t qpc = 0, x = 0, y = 0;
    // Counts moved so far, both ways summed, independent of the ring wrapping (Reflex2Warp v0.7.4, MIT): a reversal shows as travel the net turn hides.
    double travel_x = 0.0, travel_y = 0.0;
    void advance(int64_t nx, int64_t ny) {
        travel_x += std::fabs(double(nx) - double(x));
        travel_y += std::fabs(double(ny) - double(y));
        x = nx;
        y = ny;
    }
};
// Running sums with the time of each: mouse counts, or how long and how far a stick was held.
struct History {
    std::mutex mutex;
    MouseSample ring[kMouse];
    int next = 0, n = 0;

    void add(int64_t qpc, int64_t x, int64_t y);
    bool at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled);
    bool at_locked(int64_t qpc, MouseSample& out, bool* sampled, bool interpolate = true);
    bool window(int64_t start, int64_t end, bool live, int64_t& x, int64_t& y, MouseTravel& travel);
    // How often it moves between two moments: the average time from one change to the next (0: it did not move).
    int64_t pace(int64_t from, int64_t to) {
        std::lock_guard<std::mutex> lock(mutex);
        int changes = 0;
        for (int i = 1; i < n; ++i) {  // from the newest back
            const MouseSample& b = ring[(next + kMouse - i) % kMouse];
            const MouseSample& a = ring[(next + kMouse - i - 1) % kMouse];
            if (b.qpc <= from) break;
            changes += b.qpc <= to && (a.x != b.x || a.y != b.y);
        }
        return changes ? (to - from) / changes : 0;
    }
    int64_t newest() {
        std::lock_guard<std::mutex> lock(mutex);
        return n ? ring[(next + kMouse - 1) % kMouse].qpc : 0;
    }
};
History g_mouse, g_stick;
History g_lead;                   // Draw ahead's loan (record_lead)
std::atomic<bool> g_lead_any{false};
History g_stick_shaped[kStickCurves][kStickRamps];  // stick_at
double g_shaped_x[kStickCurves][kStickRamps] = {}, g_shaped_y[kStickCurves][kStickRamps] = {};
double g_ramp_x[kStickCurves][kStickRamps] = {}, g_ramp_y[kStickCurves][kStickRamps] = {};  // the push followed with each ramp
std::atomic<int64_t> g_input_delay{0};  // the newest frame's FrameCam::input_delay, for mouse_flick

// How the camera answers each input (turn_model.h): the mouse and the stick, to the side and up.
// The stick is learned through several shapes at once: as it is, and through the response curves and some of the ramps of stick_at. A game that raises the push to a
// power answers a half push with a quarter of the speed, which no single gain on the plain stick explains (Shadows, 2026-12-20: "no match"). Each shape is judged on
// every new camera (TurnModel::judge), and each axis goes by the one that has guessed best. The ramps between are close to the carry of the turn model.
constexpr int kStickShapeRamps[] = {0, 2, 4};  // of kStickRampMs
constexpr int kShapes = 1 + kStickCurves * int(std::size(kStickShapeRamps));
constexpr double kShapeBetter = 0.03;  // another shape has to be trusted this much more to take over, so that equal ones do not take turns
struct Answer {
    double least = 0.0;      // how far the input has to move in a millisecond to count (as in still_moving)
    int shapes = 1;          // the mouse has only one: its counts
    TurnModel axis[kShapes][2];
    int best[2] = {};        // the shape each axis goes by
    int64_t moved = 0;       // the newest camera time at which it moved
} g_answer[2] = {{0.02, 1}, {100.0, kShapes}};
History& shape_input(int input, int shape) {
    if (input == 0) return g_mouse;
    if (shape == 0) return g_stick;
    constexpr int ramps = int(std::size(kStickShapeRamps));
    return g_stick_shaped[(shape - 1) / ramps][kStickShapeRamps[(shape - 1) % ramps]];
}
bool g_last_turn_ok = false;
double g_last_turn[2] = {}, g_turn_before[2] = {};  // turn rates of the newest two steps, radians per second
int64_t g_turn_start[2] = {};                       // when the step before the newest one began, and the newest
void learn(const FrameCam& a, const FrameCam& b);
double input_turn(History& h, const TurnLaw& law, bool vertical, int64_t last, int64_t span, int64_t now, double rate, bool& ok);
std::atomic<int64_t> g_stick_x{0}, g_stick_y{0}, g_stick_last{0};

// The camera turned while this input moved, between `from` and `last` (the newest two cameras). Does the input still go
// the same way at `to`? 1: yes, or it cannot tell (the input did not move enough, or is not known); 0: it stopped or went
// back. `least`: how much the input has to move in a millisecond to say anything.
float still_moving(History& h, int64_t from, int64_t last, int64_t to, double least) {
    const int64_t f = qpc_freq();
    const int64_t newest = h.newest();
    if (newest < to - f * 12 / 1000) return 1.0f;  // not read lately
    to = std::min(to, newest);
    // Since the newest camera, but long enough for a few reports: an 8 ms mouse looks stopped between two of them.
    const int64_t pace = h.pace(from, last);
    if (!pace) return 1.0f;
    const int64_t window = std::max(to - last, std::clamp(pace * 5 / 2, f * 4 / 1000, f * 16 / 1000));
    int64_t x0, y0, x1, y1, x2, y2, x3, y3;
    if (!h.at(from, x0, y0, nullptr) || !h.at(last, x1, y1, nullptr) || !h.at(to - window, x2, y2, nullptr) || !h.at(to, x3, y3, nullptr)) return 1.0f;
    const double k = double(window) / double(last - from);
    const double bx = double(x1 - x0) * k, by = double(y1 - y0) * k;  // what it would have moved at the same speed
    const double ax = double(x3 - x2), ay = double(y3 - y2);
    const double b2 = bx * bx + by * by;
    const double enough = least * qpc_ms(window);
    if (b2 < enough * enough) return 1.0f;
    // A quarter less is still the same movement: a hand is never quite even.
    return float(std::clamp((ax * bx + ay * by) / b2 / 0.75, 0.0, 1.0));
}

// How much of the last turn rate is left, from the two turns before: a turn that slows down is expected to go on doing so.
float still_turning(float yaw0, float pitch0, float yaw1, float pitch1) {
    const float before = yaw0 * yaw0 + pitch0 * pitch0, now = yaw1 * yaw1 + pitch1 * pitch1;
    if (before < 1e-12f || now >= before) return 1.0f;
    const float left = (yaw0 * yaw1 + pitch0 * pitch1) / before;
    return left <= 0.0f ? 0.5f : std::min(left / 0.95f, 1.0f);  // just turned back: half, its new speed is not known yet
}

// A change of direction too big for an ordinary turn (kCut) is a fast flick and not a cut when the eye moved the way that
// turn moves it: around a point `orbit` in front of it, or not at all in first person. A cut puts the eye elsewhere.
bool is_flick(const float fwd_a[3], const float fwd_b[3], const float pos_a[3], const float pos_b[3], float scale, float orbit) {
    if (!(scale > 0.0f)) return false;
    float dot = 0.0f, off2 = 0.0f;
    for (int i = 0; i < 3; ++i) {
        dot += fwd_a[i] * fwd_b[i];
        const float d = (pos_b[i] - pos_a[i]) + orbit * (fwd_b[i] - fwd_a[i]);
        off2 += d * d;
    }
    const float most = std::min(std::max(0.35f * orbit, 10.0f * scale), 50.0f * scale);
    return dot >= kFlickDot && off2 <= most * most;
}

// Does the player turn the camera? Judged for each axis with the delay the camera answers at (Reflex2Warp v0.7.1): quick swings do not look like a menu, and neither does
// looking up against the limit.
void judge(const Step& step, bool direct) {
    const bool active = gamepad_active() || movement_key_active();
    if (active) g_last_input_qpc = qpc_now();
    const bool recent = ms_since(g_last_input_qpc.load()) < 300.0;
    float yaw = 0.0f, pitch = 0.0f;
    sensitivity(yaw, pitch);
    // A few games supply a left-pointing right vector. Match the sign already used to convert their camera motion to screen space in motion_at().
    if (!direct && g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0) yaw = -yaw;
    g_follow = g_response.observe(step, qpc_freq(), yaw, pitch, direct, active, recent);
}

void push_ratio(Ratios& r, float v, std::atomic<float>& median, std::atomic<int>& count) {
    r.v[r.next] = v;
    r.next = (r.next + 1) % kRatios;
    r.n = std::min(r.n + 1, kRatios);
    float sorted[kRatios];
    std::copy(r.v, r.v + r.n, sorted);
    std::nth_element(sorted, sorted + r.n / 2, sorted + r.n);
    median = sorted[r.n / 2];
    count = r.n;
}

// Sensitivity: while the camera turns right by an angle, its forward vector moves along its right vector by
// the angle times cos(pitch); while it looks up, along its up vector by the angle.
void measure(const FrameCam& a, const FrameCam& b, const Step& step) {
    Stretch& s = g_stretch;
    if (g_follow.load() != 1) {
        s = Stretch{};
        return;
    }
    if (!s.frames) s.start = a.qpc;
    ++s.frames;
    // Compare the turn with the reports that led to it. Summing counts from the wrong side of a reversal can even train the opposite sensitivity.
    const double x = b.ngx ? step.dx : g_response.match.x.counts;
    const double y = b.ngx ? step.dy : g_response.match.y.counts;
    if (b.ngx || x != 0) s.yaw += step.yaw;
    if (b.ngx || y != 0) s.pitch += step.pitch;
    s.dx += x;
    s.dy += y;
    s.travel_x += std::fabs(x);
    s.travel_y += std::fabs(y);
    if (s.frames < 6 || qpc_ms(b.qpc - s.start) < 40.0) return;
    if (std::fabs(s.dx) >= 30.0 && std::fabs(s.yaw) >= 0.1 && (b.ngx || (std::fabs(s.dx) >= 0.8 * s.travel_x && g_response.match.x.score >= 0.85))) {
        const double r = s.yaw / s.dx;
        if (std::fabs(r) >= 0.0005 && std::fabs(r) <= 3.0) push_ratio(g_yaw_ratios, float(r), g_sens_yaw, g_sens_yaw_n);
    }
    if (std::fabs(s.dy) >= 30.0 && std::fabs(s.pitch) >= 0.1 &&
        (b.ngx ? std::fabs(s.pitch) >= 0.15 * std::fabs(s.yaw) : (std::fabs(s.dy) >= 0.8 * s.travel_y && g_response.match.y.score >= 0.85))) {
        const double r = s.pitch / s.dy;
        if (std::fabs(r) >= 0.0005 && std::fabs(r) <= 3.0) push_ratio(g_pitch_ratios, float(r), g_sens_pitch, g_sens_pitch_n);
    }
    s = Stretch{};
}

void reset_pivot() {
    g_pivot_count = g_pivot_next = 0;
    g_pivot = 0;
    g_pivot_samples = 0;
}

// An orbit satisfies delta(position) = -radius * delta(forward). The near clip
// plane controls depth precision and need not bear any relation to this radius.
bool fit_pivot(const float a[3], const float b[3], const double dF[3], double n2, float& radius) {
    if (!(n2 > 1e-10)) return false;
    double dc[3], dot = 0.0, c2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        dc[i] = double(b[i]) - a[i];
        dot += dc[i] * dF[i];
        c2 += dc[i] * dc[i];
    }
    const double d = std::max(0.0, -dot / n2);
    if (!std::isfinite(d) || d > 1e5) return false;
    double r2 = 0;
    for (int i = 0; i < 3; ++i) {
        const double residual = dc[i] + d * dF[i];
        r2 += residual * residual;
    }
    if (!(std::sqrt(r2) <= 0.3 * std::sqrt(c2) + 1e-5 * (1.0 + d))) return false;
    radius = float(d);
    return true;
}

void step(const FrameCam& a, const FrameCam& b, int64_t dx, int64_t dy, bool aligned) {
    double dF[3], n2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        dF[i] = double(b.fwd[i]) - double(a.fwd[i]);
        n2 += dF[i] * dF[i];
    }
    const double chord = std::sqrt(n2);
    const double degrees = 2.0 * std::asin(std::min(1.0, chord * 0.5)) * kDegrees;
    double along_right = 0.0, along_up = 0.0;
    for (int i = 0; i < 3; ++i) {
        along_right += dF[i] * double(a.right[i]);
        along_up += dF[i] * double(a.up[i]);
    }
    const double yaw = along_right / std::max(0.2, std::cos(double(a.pitch))) * kDegrees;
    const double pitch = along_up * kDegrees;
    const int previous_follow = g_follow.load();
    const Step sample{b.qpc, double(dx), double(dy), yaw, pitch, degrees};
    judge(sample, b.ngx);
    if (aligned && a.up_axis == b.up_axis && degrees < kCut * kDegrees) measure(a, b, sample);
    else g_stretch = {};

    // Pivot: while an orbiting camera turns, pos + D * fwd (the point it turns around) stays where it is,
    // so pos_a - pos_b = D * (fwd_b - fwd_a). Any turn counts (the mouse's, a gamepad's); one made while the
    // camera also moved another way (the character walks) does not fit and is left out below.
    if (b.ngx) {
        if (degrees >= kCut * kDegrees || a.up_axis != b.up_axis || b.qpc - a.qpc > qpc_freq() / 10 ||
            (a.vfov > 0 && std::fabs(b.vfov - a.vfov) > 0.2f)) {
            reset_pivot();
            return;
        }
        if (g_follow.load() != 1) return;  // do not learn an orbit from a scripted shot
        if (previous_follow != 1) reset_pivot();
    }
    if (!a.position_ok || !b.position_ok || degrees < 0.3 || degrees > 30.0) return;
    float radius;
    if (!fit_pivot(a.pos, b.pos, dF, n2, radius)) return;
    g_pivots[g_pivot_next] = radius;
    g_pivot_next = (g_pivot_next + 1) % kPivots;
    g_pivot_count = std::min(g_pivot_count + 1, kPivots);
    float sorted[kPivots];
    std::copy(g_pivots, g_pivots + g_pivot_count, sorted);
    std::nth_element(sorted, sorted + g_pivot_count / 2, sorted + g_pivot_count);
    g_pivot = b.ngx && g_pivot_count < 3 ? 0.0f : sorted[g_pivot_count / 2];
    g_pivot_samples = g_pivot_count;
}

}  // namespace

void on_constants(const FrameCam& c) {
    // The mouse position this frame was rendered with: read at its Reflex simulation-start (or input-sample)
    // marker when the game sends them, else now.
    int64_t x = 0, y = 0, marker_qpc = 0;
    const bool marker = c.has_index && g_settings.use_markers && hooks::frame_ref(c.index, x, y, marker_qpc);
    if (!marker) g_input.read(x, y);
    x += lead_at(marker ? marker_qpc : c.qpc);  // what the game counted
    std::lock_guard<std::mutex> lock(g_mutex);
    // Don't extrapolate the previous shot through a direct camera's cut or projection change.
    // Filtering the new sample out of motion_at would still leave the old velocity available.
    const bool direct_cut = c.ngx && g_prev.valid && g_prev.ngx && c.orientation_ok &&
        (c.up_axis != g_prev.up_axis || c.up[c.up_axis] * g_prev.up[g_prev.up_axis] < 0 ||
         (g_prev.vfov > 0 && c.vfov > 0 && std::fabs(c.vfov - g_prev.vfov) > 0.2f) ||
         c.fwd[0] * g_prev.fwd[0] + c.fwd[1] * g_prev.fwd[1] + c.fwd[2] * g_prev.fwd[2] < std::cos(kCut));
    if (g_prev.valid && (direct_cut || c.ngx != g_prev.ngx || c.qpc - g_prev.qpc > qpc_freq() / 2)) {
        std::fill_n(g_frames, kFrames, FrameCam{});
        g_response = {};
        g_prev = {};
        g_stretch = {};
        g_follow = -1;
        reset_pivot();
        for (Answer& a : g_answer)
            for (auto& shape : a.axis)
                for (TurnModel& m : shape) m.clear();
        g_last_turn_ok = false;
    }
    g_last_qpc = c.qpc;
    // A repeated call for the same frame replaces its entry.
    int slot = -1;
    if (c.has_index)
        for (int i = 0; i < kFrames && slot < 0; ++i)
            if (g_frames[i].valid && g_frames[i].has_index && g_frames[i].index == c.index) slot = i;
    if (slot < 0) {
        slot = g_next;
        g_next = (g_next + 1) % kFrames;
    }
    g_frames[slot] = c;
    if (c.ngx)
        g_frames[slot].shot = g_prev.valid && c.qpc - g_prev.qpc <= qpc_freq() / 10 ? g_prev.shot : c.qpc;
    g_frames[slot].valid = true;
    g_frames[slot].input_qpc = marker ? marker_qpc : c.qpc;
    g_input_delay.store(c.input_delay, std::memory_order_relaxed);
    if (g_lead_any.load(std::memory_order_relaxed) && !c.ngx) {
        // The loan the picture was drawn with: as old as the mouse it shows.
        const TurnLaw& law = g_answer[0].axis[0][0].law();
        const int64_t late = c.input_delay ? c.input_delay : law.ok ? int64_t(TurnModel::lag_ms(law.lag) * double(qpc_freq()) / 1000.0) : 0;
        float yaw = 0.0f, pitch = 0.0f;
        sensitivity(yaw, pitch);
        g_frames[slot].lead_yaw = float(double(lead_at(g_frames[slot].input_qpc - late)) * std::fabs(double(yaw)) / kDegrees);
    }

    if (!c.orientation_ok) return;
    const bool same_frame = g_prev.valid && (c.has_index && g_prev.has_index ? c.index == g_prev.index : qpc_ms(c.qpc - g_prev.qpc) < 1.0);
    if (same_frame) return;
    if (g_prev.valid) step(g_prev, c, x - g_prev_x, y - g_prev_y, marker == g_prev_marker);
    if (g_prev.valid && marker == g_prev_marker && !c.ngx) learn(g_prev, g_frames[slot]);
    else g_last_turn_ok = false;
    g_prev = g_frames[slot];
    g_prev.valid = true;
    g_prev_x = x;
    g_prev_y = y;
    g_prev_marker = marker;
}

int find(bool by_index, uint32_t index, FrameCam& out, uint64_t present) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (by_index)
        for (const FrameCam& f : g_frames)
            if (f.valid && f.has_index && f.index == index) {
                out = f;
                return 2;
            }
    const FrameCam* newest = nullptr;
    for (const FrameCam& f : g_frames)
        if (f.valid && (!f.ngx || f.present <= present) && (!newest || f.qpc > newest->qpc)) newest = &f;
    if (!newest || ms_since(newest->qpc) > 500.0) return 0;
    out = *newest;
    return 1;
}

float pivot_estimate(int* samples) {
    if (samples) *samples = g_pivot_samples.load();
    return g_pivot.load();
}

int follows_mouse() {
    if (ms_since(g_last_qpc.load()) > 500.0) return -1;
    return g_follow.load();
}

const char* follow_reason() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_response.reason;
}

void note_input_activity() { g_last_input_qpc = qpc_now(); }

Sensitivity measured() {
    Sensitivity s;
    s.yaw_samples = g_sens_yaw_n.load();
    s.pitch_samples = g_sens_pitch_n.load();
    s.yaw_ok = s.yaw_samples >= 5;
    s.pitch_ok = s.pitch_samples >= 5;
    s.yaw = g_sens_yaw.load();
    s.pitch = g_sens_pitch.load();
    return s;
}

void sensitivity(float& yaw, float& pitch, const char** source) {
    const Settings& st = g_settings;
    const float manual_pitch = st.sens_pitch * (st.invert_y ? 1.0f : -1.0f);
    if (!st.sens_auto) {
        yaw = st.sens_yaw;
        pitch = manual_pitch;
        if (source) *source = "set by hand";
        return;
    }
    const Sensitivity m = measured();
    // Mouse to the right turns right in every game; only the vertical direction varies.
    yaw = m.yaw_ok ? std::fabs(m.yaw) : st.sens_yaw;
    if (m.pitch_ok)
        pitch = m.pitch;
    else if (m.yaw_ok)
        pitch = yaw * (st.invert_y ? 1.0f : -1.0f);  // until measured: as fast as yaw
    else
        pitch = manual_pitch;
    if (source)
        *source = m.yaw_ok && m.pitch_ok ? "measured from the game's camera"
                  : m.yaw_ok             ? "measured (vertical: assumed as horizontal until measured)"
                                         : "saved value (turn the camera with the mouse to measure it)";
}

namespace {

float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

struct Sample {
    int64_t t;
    uint64_t present;
    float fwd[3];
    float pitch;
    bool pos_ok;
    float pos[3];
    float lead = 0.0f;  // FrameCam::lead_yaw
};

// A frame camera's turn and movement from `base`: the yaw on the horizontal plane against the base camera's
// forward and right vectors; the movement along its horizontal right, the world's up and its horizontal forward.
struct Rel {
    float yaw = 0.0f, pitch = 0.0f, move[3] = {};
};

Rel relative(const Pose& base, const Sample& s, float flip, bool moves, float orbit) {
    Rel r;
    float h[3], hb[3], rb[3];
    for (int i = 0; i < 3; ++i) {
        h[i] = s.fwd[i];
        hb[i] = base.fwd[i];
        rb[i] = base.right[i];
    }
    h[base.axis] = hb[base.axis] = rb[base.axis] = 0.0f;
    const float nb = std::sqrt(dot3(hb, hb));
    if (nb < 1e-3f) return r;  // looking straight up or down
    for (float& d : hb) d /= nb;
    // With camera roll, flattening the right vector alone gives even a still frame a yaw.
    const float along = dot3(rb, hb);
    for (int i = 0; i < 3; ++i) rb[i] -= along * hb[i];
    const float nr = std::sqrt(dot3(rb, rb));
    if (nr < 1e-3f) return r;
    for (float& d : rb) d /= nr;
    r.yaw = std::atan2(dot3(h, rb), dot3(h, hb)) * flip;
    r.pitch = s.pitch - base.pitch;
    if (moves && s.pos_ok) {
        // Interpolate the position of the subject, not a chord through its orbit. A turn
        // around a stationary subject must have zero residual shift, even at low frame rates.
        float d[3];
        for (int i = 0; i < 3; ++i) d[i] = (s.pos[i] - base.pos[i]) + orbit * (s.fwd[i] - base.fwd[i]);
        r.move[0] = dot3(d, rb) * flip;
        r.move[1] = d[base.axis] * base.up_side;
        r.move[2] = dot3(d, hb);
    }
    return r;
}

// The turn rate of the step that starts at camera `last` and takes `span`, from the input that makes it: what is known of it at `now`.
double input_turn(History& h, const TurnLaw& law, bool vertical, int64_t last, int64_t span, int64_t now, double rate, bool& ok) {
    ok = false;
    if (!law.ok) return 0.0;
    const int64_t f = qpc_freq();
    const int64_t from = last - int64_t(TurnModel::lag_ms(law.lag) * double(f) / 1000.0);
    const int64_t to = std::min({from + span, now, h.newest()});
    if (to - from < f * 4 / 1000) return 0.0;  // too little of it: a mouse reports every 1 to 8 ms
    int64_t x0, y0, x1, y1;
    if (!h.at(from, x0, y0, nullptr) || !h.at(to, x1, y1, nullptr)) return 0.0;
    ok = true;
    return law.gain * double(vertical ? y1 - y0 : x1 - x0) * double(f) / double(to - from) + law.carry * rate;
}

// A new camera: checks what the input said about this turn against the plain guess, then learns from it.
void learn(const FrameCam& a, const FrameCam& b) {
    const int64_t f = qpc_freq(), span = b.input_qpc - a.input_qpc;
    if (a.ngx || b.ngx || a.up_axis != b.up_axis || span < f / 1000 || span > f / 10) {
        g_last_turn_ok = false;
        return;
    }
    Sample s;
    std::memcpy(s.fwd, b.fwd, sizeof(s.fwd));
    s.pitch = b.pitch;
    Rel r = relative(pose_of(a), s, 1.0f, false, 0.0f);
    // The turn the mouse made, without what Draw ahead added.
    r.yaw -= (b.lead_yaw - a.lead_yaw) * (g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0.0f ? -1.0f : 1.0f);
    if (std::fabs(r.yaw) > kCut || std::fabs(r.pitch) > kCut) {
        g_last_turn_ok = false;
        return;
    }
    const double per = double(f) / double(span);
    const double turn[2] = {double(r.yaw) * per, double(r.pitch) * per};
    const int64_t sent = a.input_qpc + std::min(span / 2, f / 60);  // about when the guess was needed
    if (g_last_turn_ok) {
        // The plain guess, as in motion_at().
        double hold = still_turning(float(g_turn_before[0]), float(g_turn_before[1]), float(g_last_turn[0]), float(g_last_turn[1]));
        hold = std::min({hold, double(still_moving(g_mouse, g_turn_start[1], a.input_qpc, sent, 0.4)), double(still_moving(g_stick, g_turn_start[1], a.input_qpc, sent, 4000.0))});
        for (int which = 0; which < 2; ++which) {
          Answer& input = g_answer[which];
          for (int shape = 0; shape < input.shapes; ++shape) {
            History& history = shape_input(which, shape);
            double x[TurnModel::kLags], y[TurnModel::kLags];
            bool known[TurnModel::kLags];
            double most = 0.0;
            for (int i = 0; i < TurnModel::kLags; ++i) {
                const int64_t lag = int64_t(TurnModel::lag_ms(i) * double(f) / 1000.0);
                int64_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                bool s0 = false, s1 = false;
                known[i] = history.at(a.input_qpc - lag, x0, y0, &s0) && history.at(b.input_qpc - lag, x1, y1, &s1) && s0 && s1;
                x[i] = known[i] ? double(x1 - x0) * per : 0.0;
                y[i] = known[i] ? double(y1 - y0) * per : 0.0;
                most = std::max({most, std::fabs(x[i]), std::fabs(y[i])});
            }
            if (shape == 0 && most > input.least * 1000.0) input.moved = b.input_qpc;
            if (!input.moved || b.input_qpc - input.moved > f / 5) break;  // not in use: what it learned stays
            for (int k = 0; k < 2; ++k) {
                TurnModel& m = input.axis[shape][k];
                const double* rates = k ? y : x;
                const bool any = std::any_of(rates, rates + TurnModel::kLags, [](double v) { return v != 0.0; });
                if (!any && std::fabs(turn[k]) < 0.002 && std::fabs(g_last_turn[k]) < 0.002) continue;  // nothing to learn from a rest
                bool ok = false;
                const double said = input_turn(history, m.law(), k != 0, a.input_qpc, span, sent, g_last_turn[k], ok);
                if (ok) m.judge(said, g_last_turn[k] * hold, turn[k]);
                m.add(turn[k], g_last_turn[k], rates, known);
            }
          }
          for (int k = 0; k < 2 && input.shapes > 1; ++k) {
            const auto trust = [&](int shape) { const TurnLaw& l = input.axis[shape][k].law(); return l.ok ? l.share : -1.0; };
            int best = input.best[k];
            for (int shape = 0; shape < input.shapes; ++shape)
                if (trust(shape) > trust(best) + (best == input.best[k] ? kShapeBetter : 0.0)) best = shape;
            input.best[k] = best;
          }
        }
    }
    for (int k = 0; k < 2; ++k) {
        g_turn_before[k] = g_last_turn_ok ? g_last_turn[k] : turn[k];
        g_last_turn[k] = turn[k];
    }
    g_turn_start[0] = g_turn_start[1];
    g_turn_start[1] = a.input_qpc;
    g_last_turn_ok = true;
}

}  // namespace

Answered answered() {
    std::lock_guard<std::mutex> lock(g_mutex);
    Answered r;
    const Answer& in = g_answer[g_answer[1].moved > g_answer[0].moved];
    r.stick = &in == &g_answer[1];
    for (int k = 0; k < 2; ++k) {
        const int shape = in.best[k];
        const TurnLaw& l = in.axis[shape][k].law();
        r.ok[k] = l.ok;
        r.lag_ms[k] = float(TurnModel::lag_ms(l.lag));
        r.carry[k] = float(l.carry);
        r.share[k] = float(l.share);
        // A full push for a second: 32767 x 1000 on the plain stick, 1000 x 1000 through a curve (stick_at).
        r.gain[k] = float(l.gain * kDegrees * (r.stick ? (shape ? 1e6 : 32767e3) : 1.0));
        r.curve[k] = shape ? (shape - 1) / int(std::size(kStickShapeRamps)) + 1 : 0;
        r.ramp_ms[k] = shape ? kStickRampMs[kStickShapeRamps[(shape - 1) % int(std::size(kStickShapeRamps))]] : 0;
    }
    return r;
}

Pose pose_of(const FrameCam& c) {
    Pose o;
    if (!c.valid || !c.orientation_ok || !c.input_qpc) return o;
    o.ok = true;
    o.ngx = c.ngx;
    o.axis = c.up_axis;
    o.up_side = c.up[c.up_axis] < 0.0f ? -1.0f : 1.0f;
    std::memcpy(o.fwd, c.fwd, sizeof(o.fwd));
    std::memcpy(o.right, c.right, sizeof(o.right));
    o.pitch = c.pitch;
    o.pos_ok = c.position_ok;
    std::memcpy(o.pos, c.pos, sizeof(o.pos));
    o.scale = c.depth_ok ? c.near_dist : 0.0f;
    o.t = c.input_qpc;
    return o;
}

Shift step_between(const Pose& from, const Pose& to) {
    Shift r;
    if (!from.ok || !to.ok || from.ngx != to.ngx || from.axis != to.axis || from.up_side != to.up_side) return r;
    Sample s{};
    std::memcpy(s.fwd, to.fwd, sizeof(s.fwd));
    std::memcpy(s.pos, to.pos, sizeof(s.pos));
    s.pitch = to.pitch;
    s.pos_ok = from.pos_ok && to.pos_ok;
    const float flip = !from.ngx && g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0.0f ? -1.0f : 1.0f;
    const Rel d = relative(from, s, flip, true, 0.0f);
    r.ok = true;
    r.moved = s.pos_ok;
    r.yaw = d.yaw;
    r.pitch = d.pitch;
    for (int i = 0; i < 3; ++i) r.eye[i] = d.move[i];
    return r;
}

// A fast flick the mouse explains is a turn, not a cut, even with no eye position (2026-12-20, RE Village through HSF's flow camera: a 25.6 degree
// flick within one 25 ms frame was taken for a cut, and two pictures went without a turn). The mouse is read at the two frames' input times, earlier
// by the game's delay, and its turn must be within half to twice the picture's. Up to 60 degrees (kFlickDot).
static bool mouse_flick(const float fwd_a[3], int64_t t_a, const float fwd_b[3], int64_t t_b) {
    if (g_sens_yaw_n.load() < 5 || g_sens_pitch_n.load() < 5 || t_b <= t_a) return false;
    const float dot = dot3(fwd_a, fwd_b);
    if (dot < kFlickDot) return false;
    const double picture = std::acos(std::min(dot, 1.0f)) * kDegrees;
    const int64_t delay = g_input_delay.load(std::memory_order_relaxed);
    int64_t x0, y0, x1, y1;
    if (!g_mouse.at(t_a - delay, x0, y0, nullptr) || !g_mouse.at(t_b - delay, x1, y1, nullptr)) return false;
    const double mouse = std::hypot(double(x1 - x0) * g_sens_yaw.load(), double(y1 - y0) * g_sens_pitch.load());
    return mouse >= 0.5 * picture && mouse <= 2.0 * picture;
}

// A direct DLSS camera has no frame number, so there every big change stays a cut.
static bool flick(const Pose& a, const Pose& b, float orbit) {
    if (a.ngx || b.ngx || dot3(a.right, b.right) < kFlickDot) return false;
    if (a.pos_ok && b.pos_ok) return is_flick(a.fwd, b.fwd, a.pos, b.pos, b.scale, orbit);
    return mouse_flick(a.fwd, a.t, b.fwd, b.t);
}

bool continuous(const Pose& a, const Pose& b, float orbit) {
    if (!a.ok || !b.ok || a.ngx != b.ngx || a.axis != b.axis || a.up_side != b.up_side || b.t <= a.t) return false;
    if ((dot3(a.fwd, b.fwd) < 0.92f || dot3(a.right, b.right) < 0.92f) && !flick(a, b, orbit)) return false;
    if (a.pos_ok && b.pos_ok && b.scale > 0.0f) {
        float d[3];
        for (int i = 0; i < 3; ++i) d[i] = (b.pos[i] - a.pos[i]) + orbit * (b.fwd[i] - a.fwd[i]);
        const float limit = std::max(50.0f * b.scale, 0.25f * orbit);
        if (dot3(d, d) > limit * limit) return false;
    }
    return true;
}

Pose lerp_pose(const Pose& a, const Pose& b, float t, float orbit) {
    if (!a.ok || !b.ok || a.ngx != b.ngx || a.axis != b.axis || a.up_side != b.up_side) return b;
    const float dot = a.fwd[0] * b.fwd[0] + a.fwd[1] * b.fwd[1] + a.fwd[2] * b.fwd[2];
    float ka = 1.0f - t, kb = t;
    if (dot < 0.92f) {
        if (!flick(a, b, orbit)) return b;  // a cut: not interpolated
        // Over a big angle the straight line between the two directions is not an even turn.
        const float angle = std::acos(dot);
        ka = std::sin((1.0f - t) * angle) / std::sin(angle);
        kb = std::sin(t * angle) / std::sin(angle);
    }
    const auto unit = [](float v[3]) {
        const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (n > 1e-6f)
            for (int i = 0; i < 3; ++i) v[i] /= n;
    };
    Pose r = b;
    for (int i = 0; i < 3; ++i) {
        r.fwd[i] = a.fwd[i] * ka + b.fwd[i] * kb;
        r.right[i] = a.right[i] * ka + b.right[i] * kb;
    }
    unit(r.fwd);
    const float along = r.right[0] * r.fwd[0] + r.right[1] * r.fwd[1] + r.right[2] * r.fwd[2];
    for (int i = 0; i < 3; ++i) r.right[i] -= r.fwd[i] * along;
    unit(r.right);
    r.pitch = a.pitch + (b.pitch - a.pitch) * t;
    r.pos_ok = a.pos_ok && b.pos_ok;
    if (r.pos_ok)
        for (int i = 0; i < 3; ++i) {
            const float line = a.fwd[i] + (b.fwd[i] - a.fwd[i]) * t;
            r.pos[i] = a.pos[i] + ((b.pos[i] - a.pos[i]) * t + orbit * (line - r.fwd[i]));
        }
    r.t = a.t + int64_t(double(b.t - a.t) * double(t));
    return r;
}

bool motion_at(int64_t qpc, const Pose& base, bool continue_turn, Motion& out, MotionOptions options) {
    out = Motion{};
    if (!base.ok) return false;
    const bool in_game = options.in_game;
    float orbit = options.orbit;
    if (base.ngx && (qpc < base.t || qpc - base.t > qpc_freq() / 10)) return false;
    Sample s[kFrames];
    int n = 0;
    TurnLaw laws[2][2];
    History* inputs[2][2] = {};
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (options.careful && !base.ngx)
            for (int i = 0; i < 2; ++i)
                for (int k = 0; k < 2 && g_answer[i].moved && g_last_qpc.load() - g_answer[i].moved < qpc_freq() / 5; ++k) {
                    const int shape = g_answer[i].best[k];
                    laws[i][k] = g_answer[i].axis[shape][k].law();
                    inputs[i][k] = &shape_input(i, shape);
                }
        for (const FrameCam& f : g_frames) {
            if (!f.valid || !f.orientation_ok || !f.input_qpc || f.ngx != base.ngx || f.up_axis != base.axis) continue;
            Sample& e = s[n++];
            e.t = f.input_qpc;
            e.present = f.present;
            std::memcpy(e.fwd, f.fwd, sizeof(e.fwd));
            e.pitch = f.pitch;
            e.pos_ok = f.position_ok;
            std::memcpy(e.pos, f.pos, sizeof(e.pos));
            e.lead = f.lead_yaw;
        }
    }
    if (!n) return false;
    std::sort(s, s + n, [](const Sample& a, const Sample& b) { return a.t < b.t; });
    // Do not overshoot the upcoming picture while its capture is still queued.
    if (base.ngx && (in_game || options.smooth_picture)) {
        for (int i = 0; i < n; ++i)
            if (s[i].t > base.t) {
                qpc = std::min(qpc, s[i].t);
                break;
            }
    }
    // The game's "right" vector should point right; the mouse measurement tells if it does not.
    const float flip = !base.ngx && g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0.0f ? -1.0f : 1.0f;
    // Movement needs the size of the game's units (a step or a cut?): its near plane.
    const bool moves = base.pos_ok && base.scale > 0.0f;
    if (options.fit_local && moves && n >= 2) {
        // Fit before interpolation: interpolating the eye on a chord makes the
        // subject slide. Never borrow a pair that doesn't include the picture.
        int i = 1;
        while (i + 1 < n && s[i].t <= base.t) ++i;
        const Sample& a = s[i - 1];
        const Sample& b = s[i];
        if (a.pos_ok && b.pos_ok && (a.t == base.t || b.t == base.t) &&
            (!base.ngx || b.present == a.present + base.present_step) &&
            b.t > a.t && b.t - a.t <= qpc_freq() / 10) {
            double df[3], n2 = 0;
            for (int j = 0; j < 3; ++j) {
                df[j] = double(b.fwd[j]) - a.fwd[j];
                n2 += df[j] * df[j];
            }
            float radius;
            if (n2 >= 0.000025 && n2 < 0.16 && fit_pivot(a.pos, b.pos, df, n2, radius) && radius < 1000 * base.scale)
                orbit = out.local_orbit = radius;
        }
    }
    const float jump = std::max(50.0f * base.scale, base.ngx ? 0.25f * orbit : 0.0f);
    Rel r[kFrames];
    for (int i = 0; i < n; ++i) {
        r[i] = relative(base, s[i], flip, moves, orbit);
        r[i].yaw -= s[i].lead;  // where the mouse alone would have turned it: that is the view to show. `base` stays the camera the picture was drawn with.
    }
    const auto cut = [&](int i) {
        if (base.ngx && s[i].present != s[i - 1].present + base.present_step) return true;
        const Rel& a = r[i - 1];
        const Rel& b = r[i];
        if ((std::fabs(b.yaw - a.yaw) > kCut || std::fabs(b.pitch - a.pitch) > kCut) &&
            (base.ngx || (moves && s[i].pos_ok && s[i - 1].pos_ok ? !is_flick(s[i - 1].fwd, s[i].fwd, s[i - 1].pos, s[i].pos, base.scale, orbit)
                                                               : !mouse_flick(s[i - 1].fwd, s[i - 1].t, s[i].fwd, s[i].t)))) return true;
        if (!moves) return false;
        const float dx = b.move[0] - a.move[0], dy = b.move[1] - a.move[1], dz = b.move[2] - a.move[2];
        if (dx * dx + dy * dy + dz * dz <= jump * jump) return false;
        if (!options.depth_pivot || !s[i].pos_ok || !s[i - 1].pos_ok) return true;
        // An inferred orbit alone is not evidence of a cut. Check the actual eye step as well.
        float raw2 = 0;
        for (int j = 0; j < 3; ++j) {
            const float delta = s[i].pos[j] - s[i - 1].pos[j];
            raw2 += delta * delta;
        }
        return raw2 > jump * jump;
    };
    const auto set = [&](const Rel& v) {
        out.yaw = v.yaw;
        out.pitch = v.pitch;
        std::memcpy(out.move, v.move, sizeof(out.move));
    };
    int b = 0;
    while (b < n && s[b].t <= qpc) ++b;
    if (in_game || base.ngx) {
        // Even a later camera received while a list is queued must belong to this shot.
        if (qpc < base.t || qpc - base.t > qpc_freq() / 4 || s[0].t > base.t) return false;
        for (int i = 1; i < n && s[i - 1].t < qpc; ++i) {
            if (s[i].t <= base.t) continue;
            if (s[i].t - s[i - 1].t > qpc_freq() / 10 || cut(i)) return false;
        }
    }
    if (b == 0) {  // before every frame kept: the oldest
        set(r[0]);
        out.known = qpc;
        return true;
    }
    if (b < n) {  // between two frames' cameras
        const Rel& a = r[b - 1];
        const Rel& c = r[b];
        const double span = double(s[b].t - s[b - 1].t);
        const float u = span > 0.0 ? float(double(qpc - s[b - 1].t) / span) : 1.0f;
        const bool discontinuous = cut(b);
        if (s[b - 1].t <= base.t && s[b].t > base.t) out.phase = float(qpc - base.t) / float(s[b].t - base.t);
        out.sampled = qpc == s[b - 1].t || (!discontinuous && s[b].t - s[b - 1].t <= qpc_freq() / 10);
        if (discontinuous) {  // not through a cut: the nearer camera
            set(u < 0.5f ? a : c);
        } else {
            out.yaw = a.yaw + (c.yaw - a.yaw) * u;
            out.pitch = a.pitch + (c.pitch - a.pitch) * u;
            for (int i = 0; i < 3; ++i) out.move[i] = a.move[i] + (c.move[i] - a.move[i]) * u;
        }
        out.known = qpc;
        return true;
    }
    // Past the newest frame's camera (the game has not got there yet): its last rate, for a frame at most.
    const Rel& last = r[n - 1];
    set(last);
    out.known = s[n - 1].t;
    out.sampled = qpc == out.known;
    if (n >= 2 && !cut(n - 1)) {
        const Rel& prev = r[n - 2];
        const int64_t span = s[n - 1].t - s[n - 2].t;
        const int64_t freq = qpc_freq();
        int64_t budget = base.ngx ? freq * 16 / 1000 : freq / 20;
        if (base.ngx && !in_game && continue_turn && s[n - 1].t == base.t && span > 0 && span <= freq / 10) {
            // At low frame rates 16 ms leaves most of a held pan motionless.
            // Continue only a consistent angular velocity, never across a cut.
            if (n >= 3 && !cut(n - 2)) {
                const int64_t dt = s[n - 2].t - s[n - 3].t;
                if (dt > 0 && dt <= freq / 10) {
                    const float k = float(span) / float(dt);
                    const float ax = (prev.yaw - r[n - 3].yaw) * k, ay = (prev.pitch - r[n - 3].pitch) * k;
                    const float bx = last.yaw - prev.yaw, by = last.pitch - prev.pitch;
                    const float error = (ax - bx) * (ax - bx) + (ay - by) * (ay - by);
                    if (error < 0.25f * (bx * bx + by * by)) {
                        budget = freq * 42 / 1000;
                        out.steady = true;
                    }
                }
            }
        }
        const int64_t ahead = std::min({qpc - s[n - 1].t, span, budget});
        if (s[n - 1].t == base.t && span > 0) out.phase = float(ahead) / float(span);
        if (span > 0 && ahead > 0 && (!(in_game || base.ngx) || span <= qpc_freq() / 10)) {
            const float k = float(double(ahead) / double(span));
            // Raw mouse continuation adds its own orbit. Extrapolating the preceding turn's eye
            // movement as well would apply that orbit twice, even after a stop or reversal.
            if (continue_turn || !base.ngx) {
                // An established orbit is added by the caller. A steady turn alone
                // is no evidence that the subject will also keep translating.
                const float move_k = base.ngx && orbit > 0 ? float(std::min(ahead, freq * 16 / 1000)) / float(span) : k;
                for (int i = 0; i < 3; ++i) out.move[i] += (last.move[i] - prev.move[i]) * move_k;
            }
            if (continue_turn) {
                out.predicted_yaw = (last.yaw - prev.yaw) * k;
                out.predicted_pitch = (last.pitch - prev.pitch) * k;
                out.guessed = true;
                out.free_yaw = out.yaw + out.predicted_yaw;
                out.free_pitch = out.pitch + out.predicted_pitch;
                if (options.careful && !base.ngx) {
                    if (n >= 3 && !cut(n - 2) && s[n - 2].t > s[n - 3].t && s[n - 2].t - s[n - 3].t <= freq / 10) {
                        const float even = float(double(span) / double(s[n - 2].t - s[n - 3].t));  // both turns over the same time
                        out.hold_turn = still_turning((prev.yaw - r[n - 3].yaw) * even, (prev.pitch - r[n - 3].pitch) * even, last.yaw - prev.yaw, last.pitch - prev.pitch);
                    }
                    out.hold_mouse = still_moving(g_mouse, s[n - 2].t, s[n - 1].t, qpc, 0.4);
                    out.hold_stick = still_moving(g_stick, s[n - 2].t, s[n - 1].t, qpc, 4000.0);
                    const float hold = std::min({out.hold_turn, out.hold_mouse, out.hold_stick});
                    out.predicted_yaw *= hold;
                    out.predicted_pitch *= hold;
                    out.held_yaw = out.yaw + out.predicted_yaw;
                    out.held_pitch = out.pitch + out.predicted_pitch;
                    // The input that makes the next turn, as far as it has been the better guess (learn()).
                    const double seconds = double(ahead) / double(freq), per = double(freq) / double(span);
                    const int64_t now = qpc_now();
                    for (int side = 0; side < 2; ++side) {
                        const double sign = side ? 1.0 : double(flip);
                        const double rate = double(side ? last.pitch - prev.pitch : last.yaw - prev.yaw) * sign * per;
                        double turn = 0.0, share = 0.0;
                        for (int i = 0; i < 2; ++i) {
                            bool ok = false;
                            if (!inputs[i][side]) continue;
                            const double t = input_turn(*inputs[i][side], laws[i][side], side != 0, s[n - 1].t, span, now, rate, ok);
                            if (ok && laws[i][side].share > share) turn = t, share = laws[i][side].share;
                        }
                        float& predicted = side ? out.predicted_pitch : out.predicted_yaw;
                        const double most = double(kCut);
                        predicted = float(double(predicted) * (1.0 - share) + std::clamp(turn * sign * seconds, -most, most) * share);
                        out.by_input = std::max(out.by_input, float(share));
                    }
                }
                out.yaw += out.predicted_yaw;
                out.pitch += out.predicted_pitch;
            }
        }
    }
    return true;
}

bool take_sensitivity_update() {
    Settings& st = g_settings;
    if (!st.sens_auto) return false;
    const Sensitivity m = measured();
    bool changed = false;
    if (m.yaw_samples >= 15) {
        const float y = std::fabs(m.yaw);
        if (std::fabs(y - st.sens_yaw) > 0.03f * y) {
            st.sens_yaw = y;
            changed = true;
        }
    }
    if (m.pitch_samples >= 15) {
        const float p = std::fabs(m.pitch);
        if (std::fabs(p - st.sens_pitch) > 0.03f * p || (m.pitch > 0.0f) != st.invert_y) {
            st.sens_pitch = p;
            st.invert_y = m.pitch > 0.0f;
            changed = true;
        }
    }
    return changed;
}

void record_mouse(int64_t qpc, int64_t x, int64_t y) { g_mouse.add(qpc, x, y); }
void record_lead(int64_t qpc, int64_t before, int64_t after) {
    g_lead.add(qpc - 1, before, 0);  // a step, not a slope from the change before
    g_lead.add(qpc, after, 0);
    g_lead_any = true;
}
int64_t lead_at(int64_t qpc) {
    int64_t x = 0, y = 0;
    return g_lead_any.load(std::memory_order_relaxed) && g_lead.at(qpc, x, y, nullptr) ? x : 0;
}

bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled) { return g_mouse.at(qpc, x, y, sampled); }

std::atomic<int64_t> g_trace_until{0};

bool mouse_window(int64_t start, int64_t end, bool live, int64_t& x, int64_t& y, MouseTravel& travel) {
    return g_mouse.window(start, end, live, x, y, travel);
}

void add_stick(int64_t qpc, int x, int y) {
    const int64_t last = g_stick_last.exchange(qpc);
    const int64_t f = qpc_freq();
    // A stick is a speed, the mouse a distance: summed over the milliseconds it was held, the two read the same.
    if (last && qpc > last && qpc - last < f / 10 && input::stick_active(0, 0, x, y)) {
        const double ms = qpc_ms(qpc - last);
        g_stick_x += std::llround(double(x) * ms);
        g_stick_y += std::llround(double(y) * ms);
    }
    g_stick.add(qpc, g_stick_x, g_stick_y);
    // The same through each response curve a game may give its stick (stick_at).
    if (last && qpc > last && qpc - last < f / 10) {
        const double ms = qpc_ms(qpc - last);
        constexpr double kDead = 8689.0;
        const auto push = [&](int v) {
            const double a = std::fabs(double(v));
            return a <= kDead ? 0.0 : std::min(1.0, (a - kDead) / (32767.0 - kDead)) * (v < 0 ? -1.0 : 1.0);
        };
        const double px = push(x), py = push(y);
        for (int c = 0; c < kStickCurves; ++c) {
            const double k = double(c + 1);
            const double vx = std::copysign(std::pow(std::fabs(px), k), px), vy = std::copysign(std::pow(std::fabs(py), k), py);
            for (int r = 0; r < kStickRamps; ++r) {
                const double follow = kStickRampMs[r] > 0 ? 1.0 - std::exp(-ms / double(kStickRampMs[r])) : 1.0;
                g_ramp_x[c][r] += (vx - g_ramp_x[c][r]) * follow;
                g_ramp_y[c][r] += (vy - g_ramp_y[c][r]) * follow;
                g_shaped_x[c][r] += g_ramp_x[c][r] * ms * 1000.0;
                g_shaped_y[c][r] += g_ramp_y[c][r] * ms * 1000.0;
            }
        }
    } else {
        // A gap in the readings (no controller for a while): the ramps start again from rest.
        for (int c = 0; c < kStickCurves; ++c)
            for (int r = 0; r < kStickRamps; ++r) g_ramp_x[c][r] = g_ramp_y[c][r] = 0.0;
    }
    for (int c = 0; c < kStickCurves; ++c)
        for (int r = 0; r < kStickRamps; ++r) g_stick_shaped[c][r].add(qpc, std::llround(g_shaped_x[c][r]), std::llround(g_shaped_y[c][r]));
}

bool stick_at(int curve, int ramp, int64_t qpc, int64_t& x, int64_t& y) {
    if (curve < 0 || curve >= kStickCurves || ramp < 0 || ramp >= kStickRamps) return false;
    return g_stick_shaped[curve][ramp].at(qpc, x, y, nullptr);
}

void record_stick(int64_t qpc) {
    const int64_t f = qpc_freq();
    if (qpc - g_stick_last.load() < f * 4 / 1000) return;
    int x = 0, y = 0;
    if (g_input.right_stick(x, y)) return add_stick(qpc, x, y);
    // gamepad_active() finds the pad; an empty slot is slow to ask, so only the one in use is read here.
    const int slot = g_pad_slot.load();
    if (slot < 0 || qpc - g_pad_qpc.load() > f) return;
    const XGetState get = xinput();
    XState s{};
    if (!get || get(uint32_t(slot), &s) != 0) {
        g_pad_slot = -1;
        return;
    }
    add_stick(qpc, s.pad.rx, s.pad.ry);
}

namespace {

void History::add(int64_t qpc, int64_t x, int64_t y) {
    std::lock_guard<std::mutex> lock(mutex);
    MouseSample s{qpc, x, y};
    if (n) {
        s = ring[(next + kMouse - 1) % kMouse];
        if (qpc <= s.qpc) return;
        s.qpc = qpc;
        s.advance(x, y);
    }
    ring[next] = s;
    next = (next + 1) % kMouse;
    n = std::min(n + 1, kMouse);
}

bool History::at_locked(int64_t qpc, MouseSample& out, bool* sampled, bool interpolate) {
    if (sampled) *sampled = false;
    if (!n) return false;
    const int oldest = (next + kMouse - n) % kMouse;
    const MouseSample& last = ring[(next + kMouse - 1) % kMouse];
    const MouseSample& first = ring[oldest];
    if (sampled) *sampled = qpc >= first.qpc && qpc <= last.qpc;
    if (qpc >= last.qpc) {
        out = last;
        return true;
    }
    if (qpc < first.qpc) {
        out = first;
        return false;
    }
    int lo = 0, hi = n - 1;  // ages from the oldest sample
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (ring[(oldest + mid) % kMouse].qpc <= qpc)
            lo = mid;
        else
            hi = mid;
    }
    const MouseSample& a = ring[(oldest + lo) % kMouse];
    out = a;
    if (!interpolate || qpc == a.qpc) return true;
    const MouseSample& b = ring[(oldest + hi) % kMouse];
    const double t = b.qpc > a.qpc ? double(qpc - a.qpc) / double(b.qpc - a.qpc) : 0.0;
    out.qpc = qpc;
    out.advance(a.x + std::llround((double(b.x) - double(a.x)) * t), a.y + std::llround((double(b.y) - double(a.y)) * t));
    return true;
}

bool History::at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled) {
    std::lock_guard<std::mutex> lock(mutex);
    MouseSample s;
    const bool ok = at_locked(qpc, s, sampled);
    if (n) {
        x = s.x;
        y = s.y;
    }
    return ok;
}

// Reflex2Warp v0.7.4 (MIT): the counts at `end` (live: the caller's own, already read) and how far the mouse travelled since `start`, both ways summed.
bool History::window(int64_t start, int64_t end, bool live, int64_t& x, int64_t& y, MouseTravel& travel) {
    std::lock_guard<std::mutex> lock(mutex);
    travel = {};
    MouseSample a, b;
    // The live counts already describe the end. Don't interpolate towards a newer report that arrived while taking the lock.
    if (!at_locked(end, b, nullptr, !live)) return live;
    if (live)
        b.advance(x, y);
    else {
        x = b.x;
        y = b.y;
    }
    // With incomplete history the caller can still bound the net turn.
    if (start < end && start <= b.qpc && at_locked(start, a, nullptr)) {
        travel.has_start = true;
        travel.x = b.travel_x - a.travel_x;
        travel.y = b.travel_y - a.travel_y;
    }
    return true;
}

}  // namespace

}  // namespace hsf::reflex2::camera
