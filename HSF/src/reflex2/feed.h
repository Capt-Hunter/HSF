#pragma once
// Ported from Reflex2Warp v0.6.1's hooks.h by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// What the warp gets from the game's own NVIDIA libraries:
//  * _nvngx.dll (the driver's NGX core), through ngx_input.cpp's hooks: every DLSS evaluation hands over the frame's depth buffer (copied for the warp when the
//    game tags none), and DLSS Frame Generation's evaluations tell that frame generation is on. DLSS Ray Reconstruction also hands over its camera matrices, for
//    games that send Streamline no constants. NVIDIA's Frame Warp is made on the game's NGX context with the same functions.
//  * sl.interposer.dll, through sl_game.cpp's hooks: the depth and HUD-less picture a game tags for frame generation, and its camera (slSetConstants).
//  * nvapi64.dll: NvAPI_D3D_SetLatencyMarker, the NVIDIA Reflex markers. SIMULATION_START / INPUT_SAMPLE say when the game read the mouse for a frame, PRESENT_START
//    which frame is presented.
#include "common.h"
#include <atomic>
#include <mutex>

struct ID3D12GraphicsCommandList;
struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace hsf::reflex2::camera { struct FrameCam; }

namespace hsf::reflex2::hooks {

void remember_features();  // from the start of the run: which NGX handle is DLSS and which is frame generation, for a switch that is turned on later
void start();  // HSF's Streamline and NGX hooks hand their calls over from here on
void stop();
void poll();   // on the present thread: finds NGX and hooks the markers once the game has loaded them

// Decode one direct DLSS evaluation without publishing its pose or changing input history.
bool decode_camera(const float world_to_view[16], const float view_to_clip[16], int inverted, camera::FrameCam& out);

// NGX's functions, past HSF's hooks. nullptr until _nvngx.dll is there and HSF has looked at it.
struct NgxApi {
    int (*allocate_parameters)(NVSDK_NGX_Parameter** out) = nullptr;
    int (*destroy_parameters)(NVSDK_NGX_Parameter* params) = nullptr;
    int (*create_feature)(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) = nullptr;
    int (*evaluate_feature)(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params,
                            void* progress_callback) = nullptr;
    int (*release_feature)(NVSDK_NGX_Handle* handle) = nullptr;
    // create_feature and evaluate_feature are the exports (the front door, past every add-on's hook like the game's calls), not HSF's way past its own hook.
    bool front = false;
    // Use these, not the two pointers: they take ngx_mutex the right way for either.
    int create(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) const;
    int evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) const;
};
const NgxApi* ngx();
// Held around every NGX create / evaluate call, the game's and HSF's, so that the warp's calls on the present thread never run inside NGX at the same time as a
// game render thread's.
std::recursive_mutex& ngx_mutex();

struct Info {
    std::atomic<bool> marker_hooked{false};
    std::atomic<int64_t> dlss_qpc{0};        // last DLSS (super resolution / ray reconstruction) evaluation
    std::atomic<int64_t> fg_qpc{0};          // last frame generation evaluation with interpolation on (NVIDIA's or XeMFG's)
    std::atomic<int64_t> constants_qpc{0};   // last Streamline constants with a camera
    std::atomic<uint32_t> constants_index{0};  // ... and their frame's index
    std::atomic<int64_t> ngx_camera_qpc{0};  // last DLSS Ray Reconstruction camera matrices
    std::atomic<int64_t> sl_hudless_qpc{0};  // last Streamline HUD-less tag
    std::atomic<int> dlss_depth_inverted{-1};  // from the DLSS create flags (-1 unknown)
    std::atomic<int> sl_depth_inverted{-1};    // from the game's Streamline constants
    std::atomic<int64_t> tagged_qpc{0};        // last Streamline depth tag with a frame token
    std::atomic<uint32_t> tagged_index{0};     // ... and that frame's index
    std::atomic<uint64_t> foreign_present_markers{0};  // PRESENT_START of no frame the game started (another swap chain's presents): ignored
    std::atomic<uint64_t> foreign_input_markers{0};    // markers from outside Streamline (the game's own Reflex, another add-on) once Streamline sends its own: left out
    std::atomic<uint64_t> shown_markers{0};    // OUT_OF_BAND_PRESENT_START markers of the game's frames (one per picture frame generation sends out)
    std::atomic<uint32_t> shown_thread{0};     // ... and the thread the last one came on
};
extern Info g_info;

// The mouse counts (and when they were read) at the input marker of the frame with this index (the Streamline frame token), if it is among the recent ones.
bool frame_ref(uint32_t index, int64_t& acc_x, int64_t& acc_y, int64_t& qpc);

// The game frame whose commands are being recorded now: the one its newest depth tag was for (the HUD is drawn after it), else the one after the last it presented.
// Without either, the count of presents.
uint64_t game_frame();

// The index of the frame being presented (its PRESENT_START marker, the same number as its Streamline frame token). Frame generation can distribute presents
// across several worker threads.
bool present_frame(uint32_t& index, bool frame_generation);
// Streamline itself told which frame the picture being presented on this thread belongs to (the game's marker can be a picture early).
bool picture_named();

}  // namespace hsf::reflex2::hooks
