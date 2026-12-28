#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.
// The game's camera, from the constants it hands to Streamline every frame (slSetConstants) or, for frameworks
// that call NGX directly, from the WorldToView/ViewToClip matrices DLSS Ray Reconstruction receives:
//  * each frame's projection (field of view, how its depth buffer maps to distance) and orientation,
//    looked up by Streamline frame index when the frame is captured;
//  * whether the camera turns with the mouse at all (it does not in menus that draw their own cursor);
//  * how far in front of the camera it turns around (a third-person camera orbits the character).
#include "common.h"
#include <atomic>
#include <cstdint>

namespace hsf::reflex2::camera {

struct FrameCam {
    bool valid = false;
    bool has_index = false;
    bool ngx = false;      // direct DLSS matrices, timed at evaluation rather than input
    uint32_t index = 0;    // Streamline frame index (frame token)
    uint64_t present = 0;  // the add-on's present count when the constants arrived
    int64_t qpc = 0;
    int64_t shot = 0;  // first evaluation of this continuous direct camera
    float pos[3] = {}, fwd[3] = {}, up[3] = {}, right[3] = {};
    bool orientation_ok = false;  // fwd/up/right are unit vectors
    bool position_ok = false;
    float vfov = 0.0f, aspect = 0.0f;  // radians; width / height (0: unknown)
    float pitch = 0.0f;                // radians above the world's horizontal plane
    // HSF's flow camera: `pitch` only adds up the mouse, right as a difference between frames. This is how far the camera really looks up, measured from the
    // picture (turn_view.h; 0 until measured). view_pitch() is the one a picture is turned with.
    bool level_known = false;
    float level = 0.0f;
    float view_pitch() const { return level_known ? level : pitch; }
    int up_axis = 1;                   // the world's up axis (1: y, 2: z)
    int64_t input_qpc = 0;             // when the frame read its input (its Reflex marker), else when its constants arrived
    int64_t input_delay = 0;           // the picture shows the mouse this long before input_qpc (HSF's flow camera measures the game's delay), else 0
    // View distance of a depth buffer value d: w = |lin_b / (d - lin_a)|.
    bool depth_ok = false;
    float lin_a = 0.0f, lin_b = 0.0f;
    float near_dist = 0.0f;  // view distance of the near plane
    float lead_yaw = 0.0f;   // Draw ahead turned this camera so much further to the right than the mouse says (radians)
    float near_still = 0.0f; // HSF's flow camera: what is nearer than this turns with the camera (near_still.h), 0: nothing, or not known
    int inverted = -1;       // the game's depth is reversed (-1 unknown)
    // Compare the game's motion vectors to static scenery projected into the previous frame.
    bool motion_ok = false;
    float clip_to_prev[16] = {}, mv_scale[2] = {};
};

// Hook side (a game thread).
void on_constants(const FrameCam& c);

// The matching Streamline camera (2), else the newest recent camera (1), or none (0).
// Never borrow a direct DLSS camera from a later local present.
int find(bool by_index, uint32_t index, FrameCam& out, uint64_t present = ~0ull);

// How far in front of the camera it turns around, estimated from how its position moved while it turned
// with the mouse (about 0 for a first-person camera). `samples`: how many turns the estimate is based on.
float pivot_estimate(int* samples = nullptr);

// 1: the camera turns with the mouse (or turns while the mouse rests: a gamepad); 0: the mouse moves but the
// camera does not (a menu with the game's own cursor, a cutscene); -1: unknown (no camera data recently).
int follows_mouse();
const char* follow_reason();  // why, for HSF.log
// Marks player input (used by tests; the add-on polls the mouse, XInput and movement keys itself).
void note_input_activity();

// How far the game's camera turns per raw mouse count, measured from its orientation in consecutive frames
// against the mouse position each frame read (Reflex markers): the median of recent short stretches of
// turning. Degrees per count, signed: yaw > 0 turns right for mouse movement to the right, pitch < 0 looks
// down for mouse movement down (the usual; > 0: inverted).
struct Sensitivity {
    bool yaw_ok = false, pitch_ok = false;
    float yaw = 0.0f, pitch = 0.0f;
    int yaw_samples = 0, pitch_samples = 0;
};
Sensitivity measured();

// What the warp uses (degrees per count, signed as above): the measured sensitivity when automatic (until
// it is measured: the one saved last time), else the configured one. `source` (optional): a description.
void sensitivity(float& yaw, float& pitch, const char** source = nullptr);

// The measured sensitivity changed enough to be saved (cleared by the call).
bool take_sensitivity_update();

// A frame's camera, to warp its picture to where the game's camera was at another moment.
struct Pose {
    bool ok = false;
    bool ngx = false;
    uint32_t present_step = 1;  // direct evaluations are one game frame (one FG group) apart
    int axis = 1;          // the world's up axis
    float up_side = 1.0f;  // +1: up is that axis' positive direction
    float fwd[3] = {}, right[3] = {};
    float pitch = 0.0f;  // radians above the horizon
    bool pos_ok = false;
    float pos[3] = {};
    float scale = 0.0f;  // its near-plane distance in game units (0: unknown; the camera's movement is then left out)
    int64_t t = 0;       // the frame's input time (FrameCam::input_qpc)
};
Pose pose_of(const FrameCam& c);

// `to` seen from `from`: turned `yaw` right and `pitch` up (radians), its eye moved along the first one's right, the world's up and forward on the horizontal plane.
struct Shift {
    bool ok = false, moved = false;  // moved: both positions are known
    float yaw = 0.0f, pitch = 0.0f, eye[3] = {};
};
Shift step_between(const Pose& from, const Pose& to);

// Whether two consecutive game cameras can describe the same continuous motion. A turn of more than about 23 degrees
// in one frame is a fast flick, not a cut, when the eye moved the way the turn moves it (up to 60 degrees).
bool continuous(const Pose& a, const Pose& b, float orbit = 0.0f);

// A pose part of the way (`t`, 0..1) from `a` to `b`: the camera of a picture DLSS Frame Generation made between two
// of the game's frames. `b` itself across a cut (see continuous()) or when `a` is unusable.
Pose lerp_pose(const Pose& a, const Pose& b, float t, float orbit = 0.0f);

// The game's camera at some moment, relative to a frame's camera.
struct Motion {
    float yaw = 0.0f, pitch = 0.0f;  // radians: to the right, up
    float predicted_yaw = 0, predicted_pitch = 0;  // only the part beyond the newest camera
    float local_orbit = 0;           // radius fitted to this interval while the median warms up
    float move[3] = {};              // how far the eye moved: along the frame camera's right, the world's up, its forward
    int64_t known = 0;               // up to this moment it comes from the game's cameras (after it: continued)
    float phase = 1.0f;              // fraction of the source interval, frozen at the prediction limit
    bool sampled = false;            // exact sample or interpolation within one continuous shot
    bool steady = false;             // two consecutive angular velocities agree
    // Past the newest camera the turn is a guess. With MotionOptions::careful it is held back by the smallest of these
    // (1: not held back), and free_yaw/free_pitch is the turn without holding back.
    bool guessed = false;
    float hold_turn = 1.0f, hold_mouse = 1.0f, hold_stick = 1.0f;
    float free_yaw = 0.0f, free_pitch = 0.0f;
    float held_yaw = 0.0f, held_pitch = 0.0f;  // the turn with holding back, but without the input below
    float by_input = 0.0f;                     // how much of the guess came from the input that makes the next turn (turn_model.h), 0 to 1
};

// What was learned about how the camera answers the input in use (turn_model.h), for the log: to the side and up.
struct Answered {
    bool stick = false, ok[2] = {};
    float lag_ms[2] = {}, carry[2] = {}, share[2] = {}, gain[2] = {};  // gain: degrees per mouse count, or a second at full stick
    int curve[2] = {}, ramp_ms[2] = {};  // the stick's response curve (0: the plain stick) and ramp it goes by
};
Answered answered();

// The game's camera at time `qpc` (on the frames' input-time scale) relative to `base`: interpolated between the
// cameras of the frames around that moment (the game usually has computed a few frames past the one on screen).
// Extrapolation stops after one frame or 50 ms (16 ms for uncertain direct turns). When orbit > 0 the
// returned translation follows the pivot, leaving the caller to add the curved orbit once.
struct MotionOptions {
    bool in_game = false;
    float orbit = 0.0f;
    bool fit_local = false;
    bool depth_pivot = false;
    bool smooth_picture = false;
    bool careful = false;  // take the input that makes the next turn; without it guess less when the turn slows down, and nothing when the input has stopped
};
bool motion_at(int64_t qpc, const Pose& base, bool continue_turn, Motion& out, MotionOptions options = {});

// Mouse history: raw counts with the time they were read (the late-latch thread records them), so the
// presenter can aim at where the mouse was a moment ago.
void record_mouse(int64_t qpc, int64_t x, int64_t y);
// Draw ahead (draw_ahead.h): the counts to the right the game was lent on top of the mouse's, `before` until now, `after` from now on. lead_at: those at a moment; the
// game's own count of the mouse is mouse_at plus this.
void record_lead(int64_t qpc, int64_t before, int64_t after);
int64_t lead_at(int64_t qpc);
// Reads the right stick for the same purpose; called with every mouse sample, reads about every 4 ms.
void record_stick(int64_t qpc);
void add_stick(int64_t qpc, int x, int y);  // one reading (-32768 to 32767)
// A time past the newest sample still returns its counts, with *sampled false.
bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled = nullptr);
// The right stick summed over time through each of kStickCurves response curves and kStickRamps ramps, for HSF's flow camera (flow_camera.cpp), which finds the
// ones the game uses: outside XInput's dead zone, the stick's push from there to the edge (0 to 1) raised to the power curve + 1, followed with the ramp's
// time constant (kStickRampMs: a game that speeds the turn up after the push, or slows it down after the release), times the milliseconds, times 1000.
// x to the right, y as the stick reports it. False where the history does not reach (no controller read yet).
constexpr int kStickCurves = 3, kStickRamps = 5;
constexpr int kStickRampMs[kStickRamps] = {0, 40, 80, 140, 220};
bool stick_at(int curve, int ramp, int64_t qpc, int64_t& x, int64_t& y);

// How far the mouse travelled since a picture, both legs of a reversal included (Reflex2Warp v0.7.4, MIT). With `live` the counts passed in are the end;
// else they are replaced with the history's at `end`. has_start false: the history does not reach back to `start`, only the net turn is known.
struct MouseTravel {
    double x = 0.0, y = 0.0;
    bool has_start = false;
};
bool mouse_window(int64_t start, int64_t end, bool live, int64_t& x, int64_t& y, MouseTravel& travel);

// Until this time (qpc) the slow-move trace runs (warp.cpp trace_picture): HSF's flow camera then logs each frame's measured turn too.
extern std::atomic<int64_t> g_trace_until;

}  // namespace hsf::reflex2::camera
