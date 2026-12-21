#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.
// Frame Warp: frames are re-projected with NVIDIA's Latewarp (Reflex 2 Frame Warp, NGX feature 15) to the
// camera rotation the mouse has reached by the time the GPU runs the warp. The camera matrix buffer is
// rewritten every half millisecond until then. For small corrections the add-on can also supply the
// two cameras at recording time (see WarpRoute).
//
// Each picture is warped once, in the game's back buffer, right before it is shown: at ReShade's present event, so before ReShade's effects and overlays. With
// frame generation every picture is warped, the ones it makes from a camera between the game's two.
//
// D3D objects are created on the device the game's NGX calls see (ReShade's device proxy when ReShade
// wraps the game's device) and recorded through a command list of that device, so that NGX and ReShade
// both see what they expect. The finished lists are executed on native queues.
#include "common.h"
#include <atomic>
#include <cstdint>

struct ID3D12GraphicsCommandList;
struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12Resource;
namespace reshade::api {
struct command_queue;
struct command_list;
struct swapchain;
struct device;
}  // namespace reshade::api

namespace hsf::reflex2 {

// Where this frame's HUD-less picture came from; higher values win when several are seen in a frame.
enum class HudSource : int { none = 0, pattern_backbuffer = 1, pattern_final = 2, pattern_layer = 3, pattern_merge = 4, streamline = 5 };
constexpr int kHudSources = int(HudSource::streamline) + 1;
const char* hud_source_name(HudSource s);

// Where the warp's depth came from.
enum class DepthSource : int { none = 0, streamline = 1, dlss = 2 };

// Where one of HSF's own HUD-less copies was made, for HSF.log.
struct CopyOrigin {
    uint64_t texture = 0;  // what was copied
    uint64_t layer = 0;    // pattern_layer: what was taken for the HUD's layer
    uint32_t state = 0, thread = 0;
    bool operator==(const CopyOrigin& o) const { return texture == o.texture && layer == o.layer && state == o.state; }
};

// A resource the game tagged for Streamline (slSetTag / slSetTagForFrame).
struct SlTag {
    uint32_t type = 0;                          // sl::BufferType: 0 depth, 1 motion, 2 HUD-less, 23 UI colour/alpha, 69 UI alpha
    ID3D12GraphicsCommandList* list = nullptr;  // the command list handed over with the tag, if any
    ID3D12Resource* resource = nullptr;
    uint32_t state = 0;                         // D3D12_RESOURCE_STATES the resource is in when it is used
    bool until_present = false;                 // eValidUntilPresent: still valid when the frame is presented
    uint32_t extent[4] = {};                    // top, left, width, height (all 0: the whole texture)
    bool has_index = false;                     // tagged for a frame token (slSetTagForFrame)
    uint32_t index = 0;                         // that frame's index
};

// How each submitted warp supplied its camera, or why it kept late updates.
enum class WarpRoute : int { clean, off, turn, moving, live, no_mask, invalid, unsupported, stable_depth, count };
constexpr int kRoutes = int(WarpRoute::count);

// True while HSF records its own commands into a command list (hud_capture.cpp passes them over).
extern thread_local bool t_own_commands;

struct WarpStatus {
    char state[256] = "starting";   // what the warp does this frame, or why it does not
    char latewarp[256] = "not created";
    unsigned latewarp_error = 0;    // NGX's answer when creating or running it failed
    bool warping = false, paused = false;
    bool proxy_device = false;      // objects created through ReShade's device proxy
    HudSource hud_source = HudSource::none;
    float hud_coverage = -1.0f;     // share of the screen counted as HUD (last measurement)
    bool hud_trusted = true;
    bool big_ui = false;            // the HUD covers more than the limit with a picture that has worked: a menu (paused)
    bool reference_from_markers = false;
    float vfov_deg = 0, pitch_deg = 0, aspect = 0;
    uint32_t width = 0, height = 0;
    double record_ms = 0;
    uint64_t frames_warped = 0, presents = 0;
    bool depth_seen = false;        // a DLSS depth copy is available
    DepthSource depth_source = DepthSource::none;  // the depth this frame's warp used (none: rotation only)
    bool character_mask = false, character_motion = false;
    bool depth_pivot = false;
    int hud_match = 0, depth_match = 0, camera_match = 0;  // 2: the presented frame's own, 1: the newest, 0: none
    bool direct_camera = false, direct_matched = false;  // a direct DLSS evaluation, paired by local present or FG group
    bool hud_stale = false;         // the Streamline HUD-less tag used was not tagged for this frame
    float pivot = 0.0f;             // the camera turns around a point this far in front of it (0: around itself)
    float sens_yaw = 0.0f, sens_pitch = 0.0f;  // degrees per count the warp used (signed, see camera.h)
    char sens_source[96] = "";
    float game_fps = 0.0f, picture_fps = 0.0f;
    int turn_source = 0;            // last warp: 1 mouse, 2 game camera, 3 both
    bool movement_warped = false;   // ...and moves it with the camera's position (else it turns around the pivot)
    bool fg_on = false, fg_steady = false, fg_native_ui = false, fg_reused_ui = false;
    uint32_t fg_size = 1;
};

class Warp {
public:
    // ReShade events.
    void on_destroy_swapchain(reshade::api::swapchain* swapchain);
    void on_destroy_device(reshade::api::device* device);
    void on_init_command_list(reshade::api::command_list* cmd_list);
    // `back_buffer_state`: its D3D12_RESOURCE_STATES now, and after the warp (0, PRESENT, at the present event).
    void on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, uint32_t back_buffer_state = 0);
    // The same with the device and the back buffer (an ID3D12Resource*) given: at ReShade's finish_effects, which has no swap chain object.
    void on_frame(reshade::api::command_queue* queue, reshade::api::device* device, uint64_t back_buffer, uint32_t back_buffer_state);
    // The same with DXGI's objects, on the swap chain under Streamline that DLSS-G presents on (HSF's own Streamline route with frame generation): `queue`
    // is the one that presents, and ReShade has no queue there whose commands must go first.
    void on_native_frame(ID3D12CommandQueue* queue, ID3D12Device* device, ID3D12Resource* back_buffer, uint32_t back_buffer_state);
    // HSF's own Streamline route: the device that Streamline started NGX on, as no DLSS evaluation of the game's may ever show it.
    void note_ngx_device(ID3D12Device* device);
    void stop();  // the add-on is unloaded while the game goes on

    // From the NGX hook, right after a successful DLSS evaluation on a game render thread.
    void on_dlss_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h,
                       bool inverted, int64_t camera_qpc = 0);
    // HSF's own Streamline route, at the game's present: the depth of its frame `index`, readable as a shader resource on `queue`. `area`: the part in use
    // (x, y, width, height), or nullptr. Copied for the warp of that frame's pictures.
    void bring_depth(ID3D12CommandQueue* queue, ID3D12Resource* depth, bool inverted, uint32_t index, const uint32_t area[4]);
    // From the Streamline hook: the game's depth and HUD-less colour.
    void on_sl_tag(const SlTag& tag);
    // A HUD-less picture valid only now (game render threads). `state` is the source's D3D12_RESOURCE_STATES at that point of the list; `extent` (top, left,
    // width, height; optional): the part of the texture that holds the picture.
    bool capture_hudless(ID3D12GraphicsCommandList* list, ID3D12Resource* source_texture, uint32_t state, HudSource source,
                         const uint32_t* extent = nullptr);

    // The picture right after the game's HUD draw that HSF's HUD finder tagged as HUD-less (hsf_addon.cpp), before the game's final pass. `state`:
    // the texture's D3D12_RESOURCE_STATES at this point of the list. Paired with that HUD-less copy for the HUD mask (Settings::hud_pair).
    bool capture_with_hud(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, uint32_t width, uint32_t height);

    // The picture the game's last pass to the screen reads when its colours are not the frame's (an HDR picture, say): right before the HUD draws onto
    // it (with_hud false) and right before that pass (true), both for the game's frame `game_frame`. The two differ only by the HUD (kForeign).
    bool capture_foreign(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, uint64_t game_frame, bool with_hud, uint64_t key = 0);
    // `key`: the group of draws the copy is made before (hud_start.h), 0: by the simpler rule.
    // The copy before the HUD on this list turned out too early (the picture was drawn over after it).
    void cancel_foreign(ID3D12GraphicsCommandList* list);
    // HUD pieces drawn before the draw that copy_skip lets into the copy before the HUD (a screen effect): the back buffer right before the first of them
    // (`with_pieces` false) and right before that effect (true), on one list (shaders.h kPieces).
    bool capture_pieces(ID3D12GraphicsCommandList* list, ID3D12Resource* back_buffer, uint32_t state, uint64_t game_frame, bool with_pieces);
    // The game sends `list` to its queue: the copies above on it now have an order.
    void list_sent(ID3D12GraphicsCommandList* list);
    // HSF's own Streamline route: the game shows its frame `index` now, so the lists sent since the last one are that frame's.
    void frame_shown(uint32_t index);

    // The overlays drawn after ReShade's effects (HSF's menu and overlay, ReShade's menu): the back buffer of a real frame at ReShade's finish_effects
    // (overlay_before) and once ReShade drew its overlay, at reshade_present (overlay_after), on HSF's own command lists run on the game's `queue` (native) after ReShade's queued work. Where the two
    // differ is laid back over every warped picture, so these stay where they were drawn. Needed where pictures are warped after the overlays are drawn:
    // HSF's own Streamline route with frame generation, where DLSS-G sends the frame on with them (2026-12-20, RE Village: HSF's menu turned with the mouse).
    void overlay_before(ID3D12CommandQueue* queue, ID3D12Resource* back_buffer, uint32_t state);
    void overlay_after(ID3D12CommandQueue* queue, ID3D12Resource* back_buffer, uint32_t state);

    // hud_capture.cpp's copies, made before the HUD of the game's frame `game_frame`. Not wanted while the game hands Streamline its own HUD-less picture.
    bool wants_capture(HudSource source) const;
    bool capture_hud_free(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, HudSource source, uint64_t game_frame,
                          uint64_t layer = 0);
    bool given_up(HudSource source) const;  // its copies did not match what the game shows
    int copy_skip(HudSource source) const;  // alpha-blended draws of the frame to let through before the copy (warp.cpp, g_copy_skip)
    void invalidate_capture(HudSource source, uint64_t game_frame);  // what looked like the HUD was part of the picture

    uint64_t present_count() const;
    WarpStatus status() const;

private:
    void copy_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h, bool inverted, int64_t camera_qpc,
                    uint32_t game_frame, bool brought);
    void frame_at(reshade::api::command_queue* rqueue, ID3D12CommandQueue* native_queue, ID3D12Device* native_device, ID3D12Resource* back_buffer,
                  uint32_t back_buffer_state);
};

extern Warp g_warp;

}  // namespace hsf::reflex2
