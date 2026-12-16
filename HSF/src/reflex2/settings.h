#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// The warp's settings. The player has one switch (enabled); the rest are the values the original ships with, which Hunter tested in Witcher 3. Only the measured
// mouse sensitivity is kept in HSF.ini, for the next start.
#include <atomic>

namespace hsf::reflex2 {

struct Settings {
    std::atomic<bool> enabled{false};  // the REFLEX 2 switch
    std::atomic<bool> fg_wanted{false};  // frame generation is switched on, running or not

    // While the mouse rests, and always with frame generation, turns follow the game's own camera (Streamline constants): a gamepad, keys, or the game turning it.
    bool follow_game_camera = true;
    // ...its position too (warp for movement). A third-person camera only turns around its character: the character moves with the camera, and a warp for the
    // camera's movement would treat it as scenery, sliding back between pictures and jumping forward with each new one.
    bool warp_movement = true;
    bool warp_movement_third_person = false;
    // Protect the character during turns as well as movement, when a third-person pivot and depth are available.
    bool protect_character = true;

    // Camera model: how far the game's camera turns per raw mouse count, measured from the game's camera. The values are the last measurement.
    bool sens_auto = true;
    float sens_yaw = 0.022f;    // degrees per count
    float sens_pitch = 0.022f;  // degrees per count
    bool invert_y = false;
    bool auto_fov = true;  // use the game's projection when it sends Streamline constants
    float fov = 90.0f;     // degrees
    bool fov_horizontal = true;
    float max_angle = 20.0f;  // degrees; larger predicted turns are clamped
    float test_yaw = 0.0f;    // degrees added to every warp (to see the warp and the HUD handling work)

    // Depth and third-person cameras (need the game's Streamline camera constants).
    bool use_depth = true;        // warp with the game's depth (parallax), not as if everything were far away
    int pivot_mode = 0;           // 0: estimated from the game's camera; 1: off (first person, turn around the camera); 2: manual
    float pivot_distance = 3.0f;  // manual: the camera turns around a point this far in front of it (game units)

    // Which mouse position the finished frame was rendered with.
    bool use_markers = true;  // NVIDIA Reflex latency markers (simulation start / input sample), when the game sends them
    int presents_ago = 1;     // without markers: the frame read its input this many presents ago

    // When not to warp.
    bool skip_when_cursor = true;        // a visible mouse cursor means a menu: the mouse does not turn the camera
    bool skip_when_camera_still = true;  // the mouse moves but the game's camera does not turn (menus with the game's own cursor)

    // HUD handling.
    bool hud_enable = true;
    bool hud_streamline = true;      // the HUD-less picture the game hands to Streamline (frame generation integrations)
    bool hud_patterns = true;        // else HSF's own copy, taken right before the game draws its HUD (hud_capture.h)
    float hud_threshold = 0.03f;     // colour difference that counts as HUD
    int hud_dilate = 1;              // pixels added around the HUD
    float hud_max_coverage = 0.40f;  // a "HUD" covering more of the screen than this is not trusted

    // First-person weapon / hands: kept where they are (depth from DLSS). Off: near_exclude below does it from the distance.
    bool weapon_mask = false;
    float weapon_depth = 0.10f;  // raw depth threshold (reversed-Z: nearer than this = weapon)

    // Frame generation: every picture it shows is warped, the ones it makes from cameras between the game's frames.
    bool fg_support = true;

    // Artefacts.
    int clean_warp = 1;          // fix the camera at recording time for small turns with little parallax: 0 off, 1 when history covers the target, 2 also live views
    float edge_blur = 1.0f;      // mirror and soften uncovered screen edges (0 off, up to 2)
    float near_exclude = 0.75f;  // first-person cameras: nearer than this (game units, usually metres) is not warped (0 off)
    int debug_view = 0;          // 0 off, 1 HUD coverage, 2 no-warp mask
};

extern Settings g_settings;
void save_sensitivity();

// Third-person character protection is on (it needs the game's depth; the first-person weapon mask replaces it).
inline bool character_protection(const Settings& s) { return s.protect_character && s.use_depth && !s.weapon_mask; }

}  // namespace hsf::reflex2
