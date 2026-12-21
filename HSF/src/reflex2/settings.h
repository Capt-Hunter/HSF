#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// The warp's settings. The player has one switch (enabled); the rest are the values the original ships with, which Hunter tested in Witcher 3. Only the measured
// mouse sensitivity is kept in HSF.ini, for the next start.
#include <atomic>
#include <cstdint>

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
    bool bring_depth = true;      // Reflex2BringDepth (HSF.ini, 1 on, 0 off): on HSF's own Streamline route the warp gets the frame's depth too
    bool use_depth = true;        // warp with the game's depth (parallax), not as if everything were far away
    int pivot_mode = 0;           // 0: estimated from the game's camera; 1: off (first person, turn around the camera); 2: manual
    float pivot_distance = 3.0f;  // manual: the camera turns around a point this far in front of it (game units)

    // Which mouse position the finished frame was rendered with.
    bool use_markers = true;  // NVIDIA Reflex latency markers (simulation start / input sample), when the game sends them
    int presents_ago = 1;     // without markers: the frame read its input this many presents ago

    // When not to warp.
    bool skip_when_cursor = true;        // a visible mouse cursor means a menu: the mouse does not turn the camera
    // The mouse moves but the game's camera does not turn (menus with the game's own cursor). Off like Reflex2Warp v0.7.3: the check could hold the warp
    // paused while playing with a gamepad. The mouse turn itself still needs a camera that follows the mouse (camera::follows_mouse).
    bool skip_when_camera_still = false;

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

    // Newer pieces, each with a hidden HSF.ini switch (1 on, 0 off) so one that breaks a game can be turned off without a new build. Never written.
    bool ngx_front_door = true;   // Reflex2NgxFrontDoor: Frame Warp calls NGX through the exports like the game (no lock-order stall with other DLSS add-ons)
    // Reflex2SeeThroughHud: with frame generation, the HUD's opacity per pixel is measured on the real frame, so the scene behind see-through HUD
    // parts moves with the warp (8-bit SDR only). Off: every HUD pixel is solid, as before.
    bool see_through_hud = false;  // off by default since 2026-12-19: it broke the HUD in Shadows and Witcher 3
    // Reflex2FgNewestMouse (test only): with frame generation every picture turns to the newest mouse from its group's real frame (Reflex2Warp v0.7.4).
    // Off by default since 2026-12-20: in RE Village (HSF's flow camera, no depth for the warp) it looked awful; each picture then advances one FG
    // interval along the camera as before, with the reversal brake.
    bool fg_newest_mouse = false;
    // Reflex2StandOut: with frame generation, only a difference that stands out from the picture 10 and 40 pixels around counts as HUD, so a soft
    // change spread over the picture (DLSS 5 in RenoDX) is not HUD. Off by default since 2026-12-19: it also drops the middle of big HUD pieces
    // (the minimap in Witcher 3), which then move with the warp.
    bool stand_out = false;
    bool keep_ngx_loaded = true;  // Reflex2KeepNgx: DLSS 5 helper, NVIDIA's DLSS feature libraries stay loaded until the game exits
    // Reflex2HudPair: with frame generation, HSF also copies the picture right after the game's HUD draw (before its final pass). That copy and the
    // HUD-less one differ only by the HUD, even when a mod changes the colours in the final pass (DLSS 5 in RenoDX), so the HUD mask is exact.
    bool hud_pair = true;
    // Reflex2HudPieces: HUD parts the game draws before a screen effect of its own are held still too (shaders.h kPieces).
    bool hud_pieces = true;
    // Reflex2HudFinder: on a picture in the game's own colours, only what stays on the screen while the camera turns is held still as HUD (shaders.h kHudSteady).
    bool hud_finder = true;
    // Reflex2DrawAhead: the game's mouse input is moved ahead by a guess, so the warp has less left to correct (draw_ahead.h). Off until it has run in a game.
    bool draw_ahead = false;
    // Reflex2Bend: HSF's own warp (shaders.h kBend), which stretches the scenery beside the character, the hands and the screen's edges instead of tearing it open, in
    // place of NVIDIA's. Off until Hunter's eye has judged it.
    bool bend = false;
    // Reflex2HudSafetyNet: with frame generation, when the frame and its HUD-less picture differ softly over much of the screen (a mod that changes the
    // picture after the HUD, such as DLSS 5 in RenoDX's "present" mode) and there is no pair, the HUD is not cut out: it moves with the warp, but no halos.
    bool hud_safety_net = true;
    // Reflex2Brake: after 6 failed warps in 32 pictures, Frame Warp pauses for 1 second (after MFGAdaUnlock-RenoDx's Frame Warp, MIT).
    bool warp_brake = true;
    // Reflex2CharacterMemory: third-person character parts found in one picture stay held for about 0.15 s, so partial finds add up during turns.
    bool character_memory = true;
    // Reflex2HudHold: with frame generation, the HUD mask's edge also holds the previous game frame's HUD for one frame (less edge flicker).
    bool hud_hold = true;
    // Reflex2CameraCheck: compares the camera HSF builds from the game's constants with the game's own clipToPrevClip. 0 off, 1 only logs it,
    // 2 also pauses Frame Warp while they disagree.
    int camera_check = 1;
};

extern Settings g_settings;
void save_sensitivity();
// HSF's flow camera (flow_camera.h): how the mouse turns the camera in this game, measured in an earlier session, in HSF.ini with the name of the exe it was
// measured in. False when there is none or it is for another exe.
bool load_flow_camera(float& yaw, float& pitch, int& delay_ms);
void save_flow_camera(float yaw, float pitch, int delay_ms);
// The vertical field of view it measured (degrees), 0 when there is none for this exe.
float load_flow_view();
void save_flow_view(float degrees);
// The same for the right stick: degrees per unit of camera::stick_at, which of its models (curve * kStickRamps + ramp) and the game's delay for it.
bool load_flow_stick(float& yaw, float& pitch, int& model, int& delay_ms);
void save_flow_stick(float yaw, float pitch, int model, int delay_ms);

// Third-person character protection is on (it needs the game's depth; the first-person weapon mask replaces it).
inline bool character_protection(const Settings& s) { return s.protect_character && s.use_depth && !s.weapon_mask; }

}  // namespace hsf::reflex2
