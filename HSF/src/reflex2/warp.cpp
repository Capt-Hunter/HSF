// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.
#include "warp.h"
#include "camera.h"
#include "frame_generation.h"
#include "feed.h"
#include "flow_camera.h"
#include "draw_ahead.h"
#include "hud_capture.h"
#include "hud_pairs.h"
#include "mouse.h"
#include "settings.h"
#include "shaders.h"

#include <reshade.hpp>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <emmintrin.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hsf::reflex2 {

std::wstring dll_folder();  // reflex2.cpp: the folder NGX looks in for nvngx_latewarp.dll
bool bring_dll();           // reflex2.cpp: copies it there from HSF_streamline when it is missing

Warp g_warp;

const char* hud_source_name(HudSource s) {
    switch (s) {
        case HudSource::pattern_merge: return "HSF's copy before the draw that puts the HUD onto the picture";
        case HudSource::pattern_layer: return "HSF's copy of the picture (the HUD is on its own layer)";
        case HudSource::pattern_final: return "HSF's copy before the HUD (the game's final texture)";
        case HudSource::pattern_backbuffer: return "HSF's copy before the HUD (back buffer)";
        case HudSource::streamline: return "Streamline HUD-less tag";
        default: return "none";
    }
}

namespace {

// ----------------------------------------------------------------------------------------------------
// Constants
// ----------------------------------------------------------------------------------------------------

constexpr int kSlots = 4;                 // game-queue frames the add-on can have in flight
constexpr UINT kSlotDescriptors = 88;
constexpr int kDepthEntries = 5;          // ring of DLSS depth copies: the game may be a few frames ahead of the screen
constexpr UINT kDepthSets = 16;           // descriptor sets for the depth copies recorded into game lists
constexpr UINT kDepthSetSize = 8;
constexpr UINT kDepthBase = kSlots * kSlotDescriptors;
constexpr UINT kOverlayBase = kDepthBase + kDepthSets * kDepthSetSize;
// Two sets for the overlay layer (Warp::overlay_after), one per layer: 0..3 kOverlay's SRVs (t0 picture after the effects, t1 with the overlays), 4..7 its UAVs
// (u0 layer, u1 count), 8..12 the paste's graphics table (t0 layer, t3 count), 13..15 unused (SRVs).
constexpr UINT kOverlaySetSize = 16;
// Two sets per slot for kScrub (the picture being warped, then the finished frame a HUD-less picture is rebuilt from): 0 t0 picture after the effects, 1 t1 overlay layer, 2 t2 picture being warped, 4 u0 the result.
constexpr UINT kScrubBase = kOverlayBase + 2 * kOverlaySetSize;
constexpr UINT kScrubSetSize = 8;
constexpr UINT kHeapSize = kScrubBase + 2 * kSlots * kScrubSetSize;
constexpr UINT kRtvs = 3 * kSlots;        // one per slot, then two more per slot: the pictures frame generation made (record_compose)
constexpr int kLatewarpFeature = 15;      // NVSDK_NGX_Feature_Reserved15
constexpr DXGI_FORMAT kWarpFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // Latewarp output and UI layer
constexpr DXGI_FORMAT kWarpDepthFormat = DXGI_FORMAT_R32_FLOAT;  // the warp's depth (its own projection)
constexpr DXGI_FORMAT kMaskFormat = DXGI_FORMAT_R8_UNORM;
constexpr DXGI_FORMAT kFgLayerFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // FG HUD layer: the HUD's colour times its opacity, and the opacity (kCoverage)
constexpr DXGI_FORMAT kDepthCopyFormat = DXGI_FORMAT_R32_FLOAT;
constexpr D3D12_RESOURCE_STATES kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kAllSrv = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
constexpr int kProbeColumns = 13, kProbeRows = 9;
constexpr UINT kStatsBytes = (1 + kProbeColumns * kProbeRows) * sizeof(float);
// After the depth probes: kCoverage's count of pixels that differ from the HUD-less picture but not like a HUD (a soft change
// over the picture, see stands_out in shaders.h). The FG mask count buffer holds the HUD counts in 0..1 and these in 2..3.
constexpr UINT kWideOffset = kStatsBytes;
constexpr UINT kStatsAlloc = kStatsBytes + sizeof(uint32_t);
static_assert(kWideOffset == 472, "kWideOffset in shaders.h (kCoverage) must match");

// Descriptors inside a slot.
enum : UINT {
    kCovSrv = 0,    // t0 finished frame, t1 HUD-less, t2 tagged UI
    kCovUav = 4,    // u0 UI layer, u1 statistics
    kMaskSrv = 8,   // t0 depth, t1 optional motion
    kMaskUav = 12,  // u0 no-warp mask
    kBlitSrv = 16,  // t0 warped, t1 UI layer, t2 no-warp mask (graphics tables cover t0..t4)
    kFillUav = 24,  // u0 the warp's depth (filled with the far plane)
    kConvSrv = 28,  // t0 the game's depth
    kConvUav = 32,  // u0 the warp's depth (converted), u1 optional depth probes
    kComposeSrv = 36, // t0 finished frame, t1 HUD-less, t2 mask, t3 mask counts, t4 previous mask
    kCarrySrv = 44,   // the kCarry passes before the warp: t0 depth, t1 UI layer, t2 no-warp mask, t3 matrix buffer
    kCarryUav = 48,   // u0 shown view's map, u1 drawn picture's map, u2 the warp's depth, u3 the warped picture
    kPatchSrv = 52,   // the kCarry pass after it: t0 depth, t1 HUD-less game frame, t2 no-warp mask, t3 matrix buffer
    kForeignSrv = 56, // kForeign: t0 picture before the HUD, t1 the same with the HUD, t2 finished frame
    kForeignUav = 60, // u0 HUD-less picture in the frame's colours, u1 colour tables, u2 what stays on the screen (kHudSteady)
    kScoreSrv = 64,   // kHudSteady: t0 picture before the HUD, t1 with it
    kScoreUav = 68,   // u0 this frame's cells, u1 the earlier frame's, u2 how sure they stay, u3 counts and sums
    kBendSrv = 72,    // kBend: t0 the picture without the HUD, t1 UI layer, t2 the warp's depth, t3 no-warp mask
    kBendUav = 76,    // u0 the warped picture, u1 cells read, u2 cells written, u3 matrices; twice, the cells swapped
};
bool slot_descriptor_is_uav(UINT local) {
    return (local >= kCovUav && local < kMaskSrv) || (local >= kMaskUav && local < kBlitSrv) || (local >= kFillUav && local < kConvSrv) ||
           (local >= kConvUav && local < kComposeSrv) || (local >= kCarryUav && local < kPatchSrv) || (local >= kForeignUav && local < kScoreSrv) || (local >= kScoreUav && local < kBendSrv) || local >= kBendUav;
}

// ----------------------------------------------------------------------------------------------------
// Small helpers
// ----------------------------------------------------------------------------------------------------

DXGI_FORMAT typed_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return f;
    }
}

// Formats that can be copied into each other (same "typeless" family).
int format_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT: return 1;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 2;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return 3;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT: return 4;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT: return 5;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT: return 6;
        default: return 1000 + int(f);
    }
}

// Shader-readable view format of a depth buffer (or depth-like texture) DLSS was given.
DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

void barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    const D3D12_RESOURCE_BARRIER b = transition(r, before, after);
    l->ResourceBarrier(1, &b);
}

const char* ngx_result_hint(unsigned r) {
    switch (r) {
        case 0xBAD00001u: return "feature not supported (GPU, driver or OS)";
        case 0xBAD00002u: return "platform error";
        case 0xBAD00004u: return "feature not found: put nvngx_latewarp.dll next to nvngx_dlss.dll and restart the game";
        case 0xBAD00005u: return "invalid parameter";
        case 0xBAD00007u: return "NGX not initialised for this device";
        case 0xBAD00008u: return "unsupported input format";
        case 0xBAD0000Bu: return "unable to initialise the feature (most often nvngx_latewarp.dll is not next to the game's nvngx_dlss.dll)";
        case 0xBAD0000Cu: return "driver or feature out of date";
        case 0xBAD0000Du: return "out of GPU memory";
        case 0xBAD00011u: return "denied by NGX";
        default: return "";
    }
}

// ----------------------------------------------------------------------------------------------------
// Shaders (compiled once with the system's d3dcompiler_47.dll)
// ----------------------------------------------------------------------------------------------------

using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob**, ID3DBlob**);

HANDLE start_thread(LPTHREAD_START_ROUTINE fn) {
    HMODULE self = nullptr;  // the thread keeps the add-on loaded until it ends
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(fn), &self);
    HANDLE t = CreateThread(nullptr, 0, fn, self, 0, nullptr);
    if (!t && self) FreeLibrary(self);
    return t;
}

struct Blobs {
    ComPtr<ID3DBlob> depth_copy, depth_convert, fill, coverage, mask, near_mask, character_mask, character_hold, carry, blit_vs, blit_ps, compose_ps, foreign_clear, foreign_gather,
        foreign_build, pieces_count, pieces_build, overlay, paste_ps, scrub, score_mark, score_block, score_settle, score_label, score_link, score_tally, score_hold, bend;
    std::atomic<int> state{0};  // 0 not tried, 2 being made, 1 ready, -1 failed
} g_blobs;

bool compile_all_shaders() {
    HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = m ? reinterpret_cast<PfnD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    if (!compile) {
        logf(Log::error, "d3dcompiler_47.dll could not be loaded from System32");
        return false;
    }
    const auto one = [&](const char* source, const char* name, const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compile(source, std::strlen(source), name, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                   out.ReleaseAndGetAddressOf(), errors.GetAddressOf());
        if (FAILED(hr)) {
            logf(Log::error, "shader %s failed to compile (0x%08X): %s", name, unsigned(hr),
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            return false;
        }
        return true;
    };
    const bool ok = one(shaders::kDepthCopy, "depth_copy", "main", "cs_5_1", g_blobs.depth_copy) &&
                    one(shaders::kDepthConvert, "depth_convert", "main", "cs_5_1", g_blobs.depth_convert) &&
                    one(shaders::kFill, "fill", "main", "cs_5_1", g_blobs.fill) &&
                    one(shaders::kCoverage, "coverage", "main", "cs_5_1", g_blobs.coverage) &&
                    one(shaders::kMask, "mask", "main", "cs_5_1", g_blobs.mask) &&
                    one(shaders::kNearMask, "near_mask", "main", "cs_5_1", g_blobs.near_mask) &&
                    one(shaders::kCharacterMask, "character_mask", "main", "cs_5_1", g_blobs.character_mask) &&
                    one(shaders::kCharacterHold, "character_hold", "main", "cs_5_1", g_blobs.character_hold) &&
                    one(shaders::kCarry, "carry", "main", "cs_5_1", g_blobs.carry) &&
                    one(shaders::kForeign, "foreign_clear", "clear_main", "cs_5_1", g_blobs.foreign_clear) &&
                    one(shaders::kForeign, "foreign_gather", "gather_main", "cs_5_1", g_blobs.foreign_gather) &&
                    one(shaders::kForeign, "foreign_build", "build_main", "cs_5_1", g_blobs.foreign_build) &&
                    one(shaders::kHudSteady, "score_mark", "mark_main", "cs_5_1", g_blobs.score_mark) &&
                    one(shaders::kHudSteady, "score_block", "block_main", "cs_5_1", g_blobs.score_block) &&
                    one(shaders::kHudSteady, "score_label", "label_main", "cs_5_1", g_blobs.score_label) &&
                    one(shaders::kHudSteady, "score_link", "link_main", "cs_5_1", g_blobs.score_link) &&
                    one(shaders::kHudSteady, "score_tally", "tally_main", "cs_5_1", g_blobs.score_tally) &&
                    one(shaders::kHudSteady, "score_settle", "settle_main", "cs_5_1", g_blobs.score_settle) &&
                    one(shaders::kHudSteady, "score_hold", "hold_main", "cs_5_1", g_blobs.score_hold) &&
                    one(shaders::kBend, "bend", "main", "cs_5_1", g_blobs.bend) &&
                    one(shaders::kPieces, "pieces_count", "count_main", "cs_5_1", g_blobs.pieces_count) &&
                    one(shaders::kPieces, "pieces_build", "build_main", "cs_5_1", g_blobs.pieces_build) &&
                    one(shaders::kBlit, "blit_vs", "vs_main", "vs_5_1", g_blobs.blit_vs) &&
                    one(shaders::kBlit, "blit_ps", "ps_main", "ps_5_1", g_blobs.blit_ps) &&
                    one(shaders::kBlit, "compose_ps", "ps_compose", "ps_5_1", g_blobs.compose_ps) &&
                    one(shaders::kOverlay, "overlay", "main", "cs_5_1", g_blobs.overlay) &&
                    one(shaders::kBlit, "paste_ps", "ps_paste", "ps_5_1", g_blobs.paste_ps) &&
                    one(shaders::kScrub, "scrub", "main", "cs_5_1", g_blobs.scrub);
    return ok;
}

// The first call starts a thread: compiling took about 0.1 s, a hitch inside the game's Present. 1 ready, 0 not yet, -1 failed.
int compile_shaders() {
    int untried = 0;
    if (!g_blobs.state.compare_exchange_strong(untried, 2)) return untried == 2 ? 0 : untried;
    const HANDLE t = start_thread([](void* module) -> DWORD {
        g_blobs.state = compile_all_shaders() ? 1 : -1;
        if (module) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
        return 0;
    });
    if (t) CloseHandle(t);
    else g_blobs.state = -1;
    return 0;
}

// ----------------------------------------------------------------------------------------------------
// Camera model
// ----------------------------------------------------------------------------------------------------

// Captured with the picture. A queued list may outlive the group that produced it.
struct GameTarget {
    int64_t lead = 0;  // positive: advance from this picture by one FG interval at most. Zero: aim at now.
    bool follow = false, move = false;
    // With FG, the real frame at the end of this picture's group (Reflex2Warp v0.7.4, MIT): its mouse reference, and the turn from this picture's camera
    // to that frame's. The picture then turns to the newest mouse (fg_mouse_view). qpc 0: no reference paired with the frame's camera.
    struct {
        int64_t x = 0, y = 0, qpc = 0;
        int64_t start = 0;         // when the picture's mouse was read: qpc, or earlier by the game's delay (camera::FrameCam::input_delay)
        float yaw = 0, pitch = 0;  // radians, from this picture's camera to the real one
    } real;
};

struct CamParams {
    int64_t ref_x = 0, ref_y = 0;   // mouse counts the frame was rendered with
    int64_t ref_qpc = 0;            // when they were read (0: unknown)
    int64_t ref_start = 0;          // when the counts the picture shows were read: ref_qpc, or earlier by the game's delay
    float yaw_per_count = 0.0f;     // radians per count (mouse right = turn right)
    float pitch_per_count = 0.0f;   // radians per count, sign included (mouse down = look down)
    float max_angle = 0.35f;        // radians
    float extra_yaw = 0.0f;         // radians (test setting)
    float pitch0 = 0.0f;            // camera pitch of the rendered frame, radians
    float vfov = 1.0f, aspect = 16.0f / 9.0f;
    float orbit = 0.0f;             // the camera turns around a point this far in front of it (0: around itself)
    bool character_mask = false;    // this picture has a third-person mask, independent of the current settings
    bool depth_pivot = false;       // camera translation could not establish an orbit
    bool missing_subject_depth = false;
    float near_o = 0.1f, far_o = 1000.0f;  // the warp's projection (its depth texture is written with it)
    camera::Pose base;              // the frame's own camera (views that follow the game's camera)
    bool direct = false;            // direct DLSS camera path, without a Streamline frame token
    bool depth = false;             // the warp has real depth for this picture
    int64_t first_shown = 0;        // this picture's first refresh, also used for its late updates
    bool grouped = false;           // captured while FG was active, even if the marker was missing
    GameTarget refresh;             // frozen at capture, never read the present thread's group on a refresh
};

// A view to warp a frame to, from its rendered camera: turned `yaw` radians to the right and `pitch` up, its eye
// moved by `eye` (along the rendered camera's right, the world's up, and its forward on the horizontal plane).
struct View {
    float yaw = 0.0f, pitch = 0.0f;
    float eye[3] = {};
    bool valid = false;    // mouse or camera available, including live and predicted views
    bool sampled = false;  // the requested time was covered by input history
    // Past the game's newest camera the turn is a guess (camera::Motion::guessed): before the limits, as used and without holding back.
    struct Guess {
        bool on = false;
        float yaw = 0.0f, pitch = 0.0f, free_yaw = 0.0f, free_pitch = 0.0f, held_yaw = 0.0f, held_pitch = 0.0f, by_input = 0.0f;
        float hold_turn = 1.0f, hold_mouse = 1.0f, hold_stick = 1.0f;
        int64_t aim = 0, known = 0;
    } guess;
};

// The direction of a view turned `yaw` right and `dpitch` up from the rendered camera (in its frame: x right, y up,
// z forward on the horizontal plane).
DirectX::XMVECTOR view_forward(const CamParams& c, float yaw, float dpitch) {
    const float pt = std::clamp(std::clamp(c.pitch0, -1.5f, 1.5f) + dpitch, -1.5f, 1.5f);
    return DirectX::XMVectorSet(std::sin(yaw) * std::cos(pt), std::sin(pt), std::cos(yaw) * std::cos(pt), 0.0f);
}

// A third-person camera orbits: turning from (yaw0, pitch0) to (yaw1, pitch1), the point `c.orbit` in front of it
// stays where it is, so its eye moves by orbit * (f0 - f1).
void add_orbit(const CamParams& c, float yaw0, float pitch0, float yaw1, float pitch1, float eye[3]) {
    if (c.orbit <= 0.0f) return;
    using namespace DirectX;
    XMFLOAT3 d;
    XMStoreFloat3(&d, XMVectorScale(XMVectorSubtract(view_forward(c, yaw0, pitch0), view_forward(c, yaw1, pitch1)), c.orbit));
    eye[0] += d.x;
    eye[1] += d.y;
    eye[2] += d.z;
}

// Within the largest correction.
View clamped(const CamParams& c, View v) {
    v.yaw = std::clamp(v.yaw, -c.max_angle, c.max_angle);
    v.pitch = std::clamp(v.pitch, -c.max_angle, c.max_angle);
    return v;
}

// The two cameras of the view `v`, as Latewarp takes them (row vectors): the rendered picture's world-to-view matrix
// (its camera at the origin), the shown view's, and the projection of both (the warp's depth is written with it).
struct Cameras {
    DirectX::XMMATRIX rendered, target, proj;
};

Cameras view_cameras(const CamParams& c, const View& v) {
    using namespace DirectX;
    float eye[3] = {v.eye[0], v.eye[1], v.eye[2]};
    if (c.extra_yaw != 0.0f) add_orbit(c, v.yaw, v.pitch, v.yaw + c.extra_yaw, v.pitch, eye);  // the test turn
    const XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const float near_o = std::max(c.near_o, 1e-5f), far_o = std::max(c.far_o, near_o * 2.0f);
    Cameras k;
    k.proj = XMMatrixPerspectiveFovLH(c.vfov, c.aspect, near_o, far_o);
    k.rendered = XMMatrixLookToLH(XMVectorZero(), view_forward(c, 0.0f, 0.0f), up);
    k.target = XMMatrixLookToLH(XMVectorSet(eye[0], eye[1], eye[2], 0.0f), view_forward(c, v.yaw + c.extra_yaw, v.pitch), up);
    return k;
}

void build_matrix(float out[32], const Cameras& k) {
    using namespace DirectX;
    // Row vectors: target clip -> world -> rendered clip.
    const XMMATRIX m = XMMatrixInverse(nullptr, k.target * k.proj) * (k.rendered * k.proj);
    const XMMATRIX mi = XMMatrixInverse(nullptr, m);
    XMFLOAT4X4 a, b;
    XMStoreFloat4x4(&a, m);
    XMStoreFloat4x4(&b, mi);
    std::memcpy(out, &a, 64);
    std::memcpy(out + 16, &b, 64);
}

void build_matrix(float out[32], const CamParams& c, const View& v) {
    build_matrix(out, view_cameras(c, v));
}

template <size_t N> bool finite_matrix(const float (&m)[N]) {
    for (float x : m)
        if (!std::isfinite(x)) return false;
    return true;
}

// The blit must use exactly the same view as the warp, including the debug turn.
struct FixedView {
    float cameras[64];  // target view, projection, rendered view, projection
    float matrix[32];   // edge blur
};

bool build_fixed(FixedView& out, const Cameras& k) {
    using namespace DirectX;
    const XMMATRIX m[4] = {k.target, k.proj, k.rendered, k.proj};
    for (int i = 0; i < 4; ++i) XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out.cameras + 16 * i), m[i]);
    if (!finite_matrix(out.cameras)) return false;
    build_matrix(out.matrix, k);
    return finite_matrix(out.matrix);
}

// tomk134's Latewarp notes suggest a cheaper gather for small turns with fixed matrices. The exact
// kernel is runtime-dependent. On 310.7.0 this reduced dotted edges for rotations, but eroded nearby
// objects during translation, including an orbit around an otherwise stationary character.
constexpr float kCleanTurn = 1.9f * 3.14159265f / 180.0f;
constexpr float kCleanShift = 1.5f, kCleanExit = 2.0f;  // estimated pixels of parallax
constexpr float kThirdPersonPivot = 0.3f;

WarpRoute clean_route(const CamParams& c, const View& v, uint32_t height, bool was_clean, FixedView& out) {
    if (!height || !(c.vfov > 0 && c.vfov < 3.14159265f && c.aspect > 0 && c.near_o > 0 && c.far_o > c.near_o) ||
        !std::isfinite(c.far_o) || !std::isfinite(c.aspect) || !std::isfinite(c.pitch0) || !std::isfinite(c.orbit) ||
        !std::isfinite(v.yaw + c.extra_yaw) || !std::isfinite(v.pitch) || !finite_matrix(v.eye)) return WarpRoute::invalid;

    // Yaw and pitch are rotations about orthogonal axes. Their half-angle cosines multiply.
    const float yaw = v.yaw + c.extra_yaw;
    const float pitch0 = std::clamp(c.pitch0, -1.5f, 1.5f);
    const float pitch = std::clamp(pitch0 + v.pitch, -1.5f, 1.5f) - pitch0;
    if (std::fabs(yaw) >= kCleanTurn || std::fabs(pitch) >= kCleanTurn ||
        std::cos(0.5f * yaw) * std::cos(0.5f * pitch) <= std::cos(0.5f * kCleanTurn)) return WarpRoute::turn;

    float eye[3] = {v.eye[0], v.eye[1], v.eye[2]};
    if (c.extra_yaw != 0.0f) add_orbit(c, v.yaw, v.pitch, yaw, v.pitch, eye);
    const float d2 = eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2];
    if (d2 > 0) {
        const bool third_person = c.orbit >= kThirdPersonPivot;
        if (third_person && !c.character_mask) return WarpRoute::no_mask;
        // A post halfway to the character can move twice as far as the pivot against distant scenery.
        const float z = third_person ? 0.5f * c.orbit : std::max(g_settings.near_exclude, 4.0f * c.near_o);
        const float limit = (was_clean ? kCleanExit : kCleanShift) * 2.0f * std::tan(0.5f * c.vfov) * z / float(height);
        if (!(d2 <= limit * limit)) return WarpRoute::moving;
    }
    return build_fixed(out, view_cameras(c, v)) ? WarpRoute::clean : WarpRoute::invalid;
}

// Only the thread using the feature updates these counts. The panel can read the last completed
// interval even while opening ReShade pauses the warp.
std::atomic<float> g_route_share[kRoutes] = {-1.0f};
struct RouteHistory {
    int mode = -1;
    int64_t start = 0, last = 0;
    uint64_t next = 0;
    bool clean = false;
    unsigned count[kRoutes] = {}, total = 0;

    bool begin(int setting, uint64_t frame, int64_t now) {
        if (mode != setting || frame != next || now - last > qpc_freq() / 10) {
            *this = {};
            mode = setting;
            start = now;
        }
        return clean;
    }
    void submitted(WarpRoute route, uint64_t frame, int64_t now) {
        clean = route == WarpRoute::clean;
        next = frame + 1;
        last = now;
        ++count[int(route)];
        ++total;
        if (now - start < qpc_freq()) return;
        for (int i = 0; i < kRoutes; ++i) {
            g_route_share[i] = float(count[i]) / float(total);
            count[i] = 0;
        }
        start = now;
        total = 0;
    }
};

void store_matrix(float* dst, const float (&m)[32]) {
    std::memcpy(dst, m, sizeof(m));
    _mm_sfence();
}

void write_matrix_view(float* dst, const CamParams& c, const View& v) {
    if (!dst) return;
    float m[32];
    build_matrix(m, c, v);
    if (!finite_matrix(m)) {
        std::memset(m, 0, sizeof(m));
        for (int i = 0; i < 4; ++i) m[i * 5] = m[16 + i * 5] = 1.0f;
    }
    store_matrix(dst, m);
}

// The view turned by the mouse, from the counts the frame was rendered with to (x, y).
View mouse_view(const CamParams& c, int64_t x, int64_t y) {
    View v;
    v.valid = true;
    v.yaw = float(x - c.ref_x) * c.yaw_per_count;
    v.pitch = float(y - c.ref_y) * c.pitch_per_count;
    v = clamped(c, v);
    add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    return v;
}

void write_matrix(float* dst, const CamParams& c, int64_t x, int64_t y) { write_matrix_view(dst, c, mouse_view(c, x, y)); }

// ----------------------------------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------------------------------

// A command list executed on the game's present queue (the warp in the game's frames, or a capture).
struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;  // recorded through (ReShade's proxy when the device is wrapped)
    ID3D12CommandList* exec = nullptr;        // executed on the native queue (the native list behind `list`)
    ComPtr<ID3D12Resource> matrix;            // Latewarp.MatrixBuffer, upload heap, persistently mapped
    float* matrix_ptr = nullptr;
    ComPtr<ID3D12Resource> stats, readback;
    uint64_t fence_value = 0;
    bool stats_pending = false;
    int64_t probe_qpc = 0, probe_shot = 0;
    float probe_near = 0, probe_far = 0;
    uint32_t stats_pixels = 0;
    uint32_t stats_index = 0;
    bool stats_native = false;
    HudSource stats_source = HudSource::none;  // where the measured frame's HUD-less picture came from
    CopyOrigin stats_origin;
    ComPtr<ID3D12Resource> held[10];          // game resources this slot's list reads (7, 8: the overlay layer and its count, 9: the picture after the effects)
    std::mutex cam_mutex;
    CamParams cam;
    GameTarget target;
    std::atomic<bool> active{false};          // the latch thread keeps the matrix current
    View::Guess guess;                        // the last turn written for this picture, under cam_mutex
    bool turned = false;                      // a picture of frame generation that got a turn
    int64_t latched_qpc = 0;                  // when the mouse/stick was last read for this picture's turn (the latch thread or the submit)
    int64_t input_qpc = 0;                    // when the game read the input this picture was drawn with (0: unknown)
    // Slow-move trace (trace_picture): the last turn written for this picture (the one the GPU used) and what it was made from.
    View last_view;
    uint64_t trace_frame = 0;
    bool trace_generated = false, trace_live = false;
    float trace_fg_t = 1.0f;
    int64_t trace_submit = 0;
};

// Turn latency counter (idea from chasmlol's reflex2-framewarp-reshade pc_latency.h, MIT; HSF's own way of measuring): for each warped
// picture, how old the input it shows is when the GPU has finished it, with Reflex 2's turn and with the game's own. Flip and scan-out
// come after both the same way, so the difference is what Reflex 2 saves. The latch thread adds, the present thread reads once a second.
struct InputAge {
    std::atomic<uint64_t> pictures{0}, warp_us{0}, game_us{0};
    float warp_ms = 0, game_ms = 0;  // the last second's averages (present thread)
    int64_t window = 0;
    void add(int64_t done, int64_t latched, int64_t input) {
        const double f = 1e6 / double(qpc_freq());
        const double warp = double(done - latched) * f, game = double(done - input) * f;
        if (latched <= 0 || input <= 0 || warp < 0 || game < warp || game > 500000.0) return;
        warp_us += uint64_t(warp);
        game_us += uint64_t(game);
        ++pictures;
    }
    void roll() {
        if (ms_since(window) < 1000.0) return;
        window = qpc_now();
        const uint64_t n = pictures.exchange(0);
        const uint64_t w = warp_us.exchange(0), g = game_us.exchange(0);
        warp_ms = n ? float(double(w) / double(n) / 1000.0) : 0.0f;
        game_ms = n ? float(double(g) / double(n) / 1000.0) : 0.0f;
        static int64_t logged = 0;
        if (n && ms_since(logged) > 10000.0) {
            logged = qpc_now();
            logf(Log::info, "turn latency: the input a warped picture shows is %.1f ms old when the GPU has finished it, %.1f ms with the "
                 "game's own turn: Reflex 2 saves %.1f ms (%llu pictures in the last second)", warp_ms, game_ms, game_ms - warp_ms,
                 (unsigned long long)n);
        }
    }
};
InputAge g_input_age;

struct Dev {
    ID3D12Device* native = nullptr;  // ReShade's native device (not owned)
    ComPtr<ID3D12Device> dev;        // the device the game's NGX calls use
    bool proxy = false;
    ComPtr<ID3D12Fence> fence;       // signalled on the game's present queue
    HANDLE fence_event = nullptr;
    uint64_t fence_next = 0;
    ComPtr<ID3D12DescriptorHeap> heap, rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu0{};
    UINT inc = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv0{};
    UINT rtv_inc = 0;
    ComPtr<ID3D12RootSignature> cs_rs, gfx_rs;
    ComPtr<ID3D12PipelineState> pso_depth_copy, pso_depth_convert, pso_fill, pso_coverage, pso_mask, pso_near_mask, pso_blit, pso_compose;
    ComPtr<ID3D12PipelineState> pso_foreign_clear, pso_foreign_gather, pso_foreign_build;  // kForeign
    ComPtr<ID3D12PipelineState> pso_score_mark, pso_score_block, pso_score_label, pso_score_link, pso_score_tally, pso_score_settle, pso_score_hold;  // kHudSteady
    ComPtr<ID3D12PipelineState> pso_bend;                         // kBend
    ComPtr<ID3D12Resource> bend_cells[2], bend_matrix;
    uint32_t bend_w = 0, bend_h = 0;
    ComPtr<ID3D12PipelineState> pso_pieces_count, pso_pieces_build;  // kPieces
    ComPtr<ID3D12Resource> foreign_bins;  // kForeign's colour tables
    ComPtr<ID3D12PipelineState> pso_overlay, pso_paste, pso_scrub;  // kOverlay and ps_paste (Warp::overlay_after), kScrub (scrub_overlay)
    DXGI_FORMAT paste_format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12PipelineState> pso_character_mask, pso_character_hold, pso_carry;
    DXGI_FORMAT blit_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT compose_format = DXGI_FORMAT_UNKNOWN;  // (pso_compose was made for it; null when it could not be)
    ComPtr<ID3D12Resource> zeros;
    Slot slots[kSlots];
    int next_slot = 0;
    std::atomic<bool> ready{false};
};
Dev g_dev;
std::shared_mutex g_dev_lock;
// The back buffer's state when on_present is called and after the warp: PRESENT at ReShade's present event, RENDER_TARGET at its finish_effects (HSF's own
// Streamline route, which warps after the effects that make the flow its camera comes from). On the present thread.
thread_local D3D12_RESOURCE_STATES t_bb_state = D3D12_RESOURCE_STATE_PRESENT;  // exclusive while the device objects are created or destroyed

// The view matrix can carry reliable angles but no usable orbital translation.
// At the same screen height a raised subject should be closer than both sides.
// Keep one distance per row so a wide base cannot outweigh a narrow torso.
float subject_distance(const float* grid, float near_o, float far_o, float tracked = 0) {
    float rows[kProbeRows];
    int count = 0, matches = 0;
    for (int y = 0; y < kProbeRows; ++y) {
        const float* row = grid + kProbeColumns * y;
        const float back = std::min(std::max(row[0], row[1]), std::max(row[kProbeColumns - 2], row[kProbeColumns - 1]));
        float candidates[kProbeColumns - 4];
        int n = 0;
        bool central = false, match = false;
        for (int i = 2; i < kProbeColumns - 2; ++i) {
            const float z = row[i];
            if (!(z >= std::max(kThirdPersonPivot, 4 * near_o) && z < far_o * 0.8f)) continue;
            const bool mid = std::abs(i - kProbeColumns / 2) <= 2;
            if (mid && std::fabs(z - tracked) < tracked * 0.16f && z * 1.09f < back) match = true;
            if (!(z * 1.15f < back)) continue;
            central |= mid;
            candidates[n++] = z;
        }
        matches += match;
        if (!central && n < 2) continue;
        std::sort(candidates, candidates + n);
        rows[count++] = candidates[n / 2];
    }
    if (count >= 3) {
        std::sort(rows, rows + count);
        const float median = rows[count / 2];
        int support = 0;
        for (int i = 0; i < count; ++i) support += std::fabs(rows[i] - median) < median * 0.20f;
        if (support >= 3 && (matches < 2 || std::fabs(median - tracked) < tracked * 0.25f)) return median;
    }
    // Partial silhouettes can support an existing distance, never acquire or move it.
    return matches >= 2 ? tracked : 0.0f;
}

struct DepthPivot {
    int64_t shot = 0, last = 0, confirmed = 0;
    float radius = 0, candidate = 0;

    float tracked(int64_t id, int64_t t) const {
        return shot && id == shot && t >= confirmed && t - confirmed <= qpc_freq() / 5 ? radius : 0.0f;
    }

    void observe(int64_t id, int64_t t, float sample) {
        if (!id || t <= last) return;
        if (shot != id || t - last > qpc_freq() / 4) *this = {};
        shot = id;
        last = t;
        radius = tracked(id, t);
        if (sample > 0 && radius > 0 && std::fabs(sample - radius) < radius * 0.25f) {
            // Limit distance noise from idle animation and quantised, upscaled depth.
            radius += std::clamp((sample - radius) * 0.15f, -0.015f * radius, 0.015f * radius);
            confirmed = t;
        } else if (sample > 0 && candidate > 0 && std::fabs(sample - candidate) < candidate * 0.15f) {
            radius = (candidate + sample) * 0.5f;
            confirmed = t;
        }
        candidate = sample;
    }

    float get(const camera::FrameCam& c) const {
        return shot && c.shot == shot && c.qpc >= last && c.qpc - last <= qpc_freq() / 4 &&
               c.qpc - confirmed <= qpc_freq() / 3 ? radius : 0.0f;
    }
};

// A single status snapshot can miss brief losses of protection during a pan.
struct ProtectionStats {
    int total = 0, masked = 0, held = 0, no_depth = 0, drops = 0, gap = 0, longest = 0;
    int64_t shot = 0;
    bool acquired = false;

    void record(int64_t id, bool enabled, bool depth, bool mask, bool holding) {
        if (shot != id || !enabled) {
            shot = id;
            acquired = false;
            gap = 0;
        }
        if (!enabled || !id) return;
        ++total;
        no_depth += !depth;
        if (mask) {
            ++masked;
            held += holding;
            acquired = true;
            gap = 0;
        } else if (acquired) {
            if (!gap) ++drops;
            longest = std::max(longest, ++gap);
        }
    }

    void report() {
        if (!total) return;
        logf(Log::info, "automatic foreground: mask %d/%d, held distance %d, missing depth %d, interruptions %d, longest gap %d pictures",
             masked, total, held, no_depth, drops, longest);
        total = masked = held = no_depth = drops = longest = 0;
    }
};

struct Frame {
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> bb_copy;            // the finished frame
    ComPtr<ID3D12Resource> hud[2];             // HUD-less captures
    ComPtr<ID3D12Resource> ui, out, mask, depth;  // warp in the game's frames
    ComPtr<ID3D12Resource> shown_map, drawn_map;  // kCarry's
    ComPtr<ID3D12Resource> gen;                // warp in the game's frames: what Latewarp moves of a picture frame generation made
    ComPtr<ID3D12Resource> frame_scrub;        // the finished frame with the overlays taken out, for kForeign
    ComPtr<ID3D12Resource> scrub;              // the picture Latewarp moves with the overlays taken out (kScrub)
    // Only coverage can carry over to interpolated pictures. Keep an adjacent
    // difference mask until the GPU has validated the new one, never old UI colours.
    ComPtr<ID3D12Resource> fg_color, fg_depth, last_ui, previous_ui, mask_count;
    ComPtr<ID3D12Resource> fg_hud_pic;  // the picture right after the HUD draw, for the HUD mask (Prep::pair)
    ComPtr<ID3D12Resource> foreign_out;  // kForeign's HUD-less picture in the frame's colours, then copied to fg_color
    bool last_see = false, previous_see = false;  // last_ui / previous_ui hold a see-through HUD layer (kCoverage mode 4)
    uint32_t mask_slot = 0, previous_index = 0;
    bool previous_ok = false;
    int64_t mask_time = 0;  // most recent picture of the mask's own group, never extended by reuse
    ComPtr<ID3D12Resource> fg_character;  // computed with fg_depth before the game's motion texture can be reused
    ComPtr<ID3D12Resource> character_hold;  // character memory (kCharacterHold), always UNORDERED_ACCESS
    int64_t character_hold_qpc = 0;         // when it was last updated
    bool character_ok = false, character_motion = false;
    bool color_ok = false, depth_ok = false, last_ui_ok = false, native_ui = false;
    int64_t scene_tag = 0, color_time = 0;
    HudSource color_source = HudSource::streamline;
    CopyOrigin color_origin;
    uint32_t color_index = 0, depth_index = 0, mask_index = 0;  // the game frame each snapshot belongs to
    float depth_near = 0, depth_far = 0;
    DepthPivot depth_pivot;
    ProtectionStats protection;
};
Frame g_frame;

// HUD-less captures. g_hud_mutex guards g_frame.hud and the bookkeeping writes.
std::mutex g_hud_mutex;
std::atomic<int> g_hud_latest{-1};
std::atomic<uint64_t> g_hud_frame[2];
std::atomic<int> g_hud_source[2];
std::atomic<uint64_t> g_captures[kHudSources];

// Either valid until present or copied into a texture we own at tag time.
struct TagEntry {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint32_t extent[4] = {};  // top, left, width, height
    bool has_index = false;
    uint32_t index = 0;
    uint64_t present = 0;     // g_presents when it was tagged
    int64_t qpc = 0;
    int64_t scene_tag = 0;    // exact tag that preceded the finished UI draw, even if tokens repeat
    bool stale = false;       // (pick_tag's result) tagged more than a couple of frames ago
    bool snapshot = false;
    HudSource source = HudSource::streamline;  // HUD-less pictures
    CopyOrigin origin;
    uint64_t read_until = 0;
};
constexpr int kTagRing = 8;
struct TagRing {
    // Keep the normal tag history intact when the game switches lifetimes.
    TagEntry e[kTagRing + kSlots];
    int next = 0;
};
std::mutex g_tags_mutex;
TagRing g_tags_hudless, g_tags_depth, g_tags_motion, g_tags_ui, g_tags_alpha;
// The picture right after the game's HUD draw (Warp::capture_with_hud), indexed like the HUD-less copy taken just before that draw.
TagRing g_tags_hud_pic;
// The picture the game's last pass to the screen reads, when its colours are not the frame's: right before the HUD draws onto it, and right before
// that pass (Warp::capture_foreign). Which belong together and to which frame: hud_pairs.h. Guarded by g_tags_mutex.
struct ForeignPairs {
    PairBook<kSlots> book;
    ComPtr<ID3D12Resource> tex[kSlots][2];  // before the HUD, with it
    uint64_t key[kSlots] = {};              // the group of draws it was copied before (hud_start.h), 0: by the simpler rule
    // For the log, since its last line. renamed: pairs whose number at recording time was another frame's, which is what mixed two frames up.
    uint64_t shown = 0, none = 0, renamed = 0, no_slot = 0, taken = 0;
    int64_t log_at = 0;
} g_foreign, g_pieces;  // g_pieces: the back buffer before the HUD pieces that come ahead of a screen effect, and with them (Warp::capture_pieces)
// What stays on the screen while the camera turns: this frame's cells against an earlier frame's (kHudSteady).
struct HudScoring {
    ComPtr<ID3D12Resource> cells[2], steady, sums, readback;
    uint32_t cw = 0, ch = 0;
    int kept = 0;  // cells[kept] is the earlier frame's
    bool have = false;
    camera::Pose pose;
    int64_t time = 0, last = 0;  // the earlier frame's; the last frame's
    struct Pending {
        bool on = false, compared = false;
        uint64_t key = 0;
        uint32_t total = 0;
    } pending[kSlots];
    // For the log, since its last line.
    uint64_t pairs = 0, compared = 0, no_camera = 0, small_turn = 0, cut = 0;
    double share = 0.0, held = 0.0, turn_px = 0.0;
    float share_most = 0.0f, held_most = 0.0f;
} g_score;  // on the present thread
std::atomic<int> g_foreign_open{0};       // copies on lists that have not gone to the queue yet
std::atomic<int64_t> g_bring_shown_qpc{0};  // the last frame HSF's own Streamline route showed (Warp::frame_shown)
// The newest indexed HUD-less snapshot: its frame index and when it was taken (capture_with_hud gives its copy the same index).
std::atomic<uint32_t> g_hudless_index{0};
std::atomic<int64_t> g_hudless_qpc{0};
std::atomic<uint64_t> g_pair_copies{0};  // capture_with_hud's copies (game threads), for the log
std::atomic<int64_t> g_sl_depth_qpc{0};
std::atomic<int64_t> g_bring_depth_qpc{0};  // the last depth from Warp::bring_depth
std::atomic<int64_t> g_snapshot_depth_qpc{0};

struct DepthEntry {
    ComPtr<ID3D12Resource> tex;
    uint32_t tex_w = 0, tex_h = 0, w = 0, h = 0;
    bool inverted = true;
    uint64_t frame = ~0ull;
    uint32_t game_frame = 0;  // hooks::game_frame() as it was copied
    int64_t camera_qpc = 0;
};
std::mutex g_depth_mutex;
DepthEntry g_depth[kDepthEntries];
int g_depth_latest = -1, g_depth_next = 0;
UINT g_depth_set_next = 0;

std::mutex g_ngx_dev_mutex;
ComPtr<ID3D12Device> g_ngx_device;  // the device of the command lists the game hands to NGX
std::atomic<bool> g_reset_requested{false};

struct LatewarpFeature {
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
    uint32_t w = 0, h = 0;
    int64_t retry_qpc = 0;
    unsigned frame_id = 0;
    unsigned last_error = 0;
    char status[256] = "not created yet";
    FixedView fixed = {};  // stable addresses for the runtime's four camera parameters
    RouteHistory routes;
    bool fixed_failed = false;
} g_lw;  // used by the present thread only

void reset_routes() {
    g_lw.routes = {};
    g_route_share[0] = -1.0f;
}

std::mutex g_grave_mutex;
std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> g_grave;  // released some presents later

std::atomic<uint64_t> g_presents{0};
std::mutex g_status_mutex;
WarpStatus g_status;
int64_t g_hist_x[32] = {}, g_hist_y[32] = {}, g_hist_qpc[32] = {};
uint64_t g_frames_warped = 0;
float g_last_coverage = -1.0f;
uint64_t g_hud_untrusted_until = 0;
// HUD-less pictures (by source) that have kept a real HUD in place: when more of the screen than the limit differs
// from one of them, a menu or another large UI is on screen (not a picture that does not match).
bool g_hud_proven[kHudSources] = {};
// With frame generation: how often each of HSF's own copies (not the game's tag) gave a HUD mask within and over the limit. One that is mostly over it is not the picture
// under the HUD (AC Shadows: 4 of 5 were over), and using it now and then makes the HUD and the picture jump. It rests, and is dropped for the rest of the run
// when it keeps mixing (see g_copy_rest_until).
// The copy before the draw that merges the HUD is the right picture by how it is found, and a menu over the whole screen differs from it as much as a wrong one would: it
// only rests for a while, and is dropped when it has been wrong every time.
uint32_t g_copy_good[kHudSources] = {}, g_copy_bad[kHudSources] = {};
std::atomic<bool> g_copy_dropped[kHudSources];
std::atomic<int64_t> g_merge_rest_until{0};
std::atomic<bool> g_merge_was_good{false};
uint32_t g_merge_rests = 0;
// Since 2026-12-19 HSF's other copies rest too instead of being dropped at once: Witcher 3 lost its copy for a whole run because the first 40 frames
// (a loading screen or menu) did not match. Only a copy that keeps mixing right and wrong pictures (AC Shadows) or that never matches is dropped.
std::atomic<int64_t> g_copy_rest_until[kHudSources];
uint32_t g_copy_rests[kHudSources] = {}, g_copy_mixed[kHudSources] = {};
// Set once a copy other than the merge one has matched kDropAfter times. While the merge copy has never matched, such a proven copy is used instead
// (Witcher 3: the merge copy, found later in a run, differed in 96% of the screen and pushed aside the HUD-layer copy that matched).
std::atomic<bool> g_other_proven{false};
// The copy before the HUD comes before this many alpha-blended draws of the frame (hud_capture.cpp). A copy that never matches steps one
// draw later before it rests: the game's first alpha-blended draw can be a screen effect over the whole picture, not the HUD (2026-12-20,
// BLACKTAIL: the copy before the first one differed in 98% of the screen, steadily and softly, while the frame numbers matched).
std::atomic<int> g_copy_skip[kHudSources];
constexpr int kMaxCopySkip = 4;
int copy_skip_now() { return g_copy_skip[int(HudSource::pattern_backbuffer)].load(std::memory_order_relaxed); }
constexpr uint32_t kMixedDrop = 3;      // rests in a row, each after a stretch with right and wrong pictures mixed
constexpr uint32_t kGoodStretch = 300;  // this many right ones since the last rest: the copy is fine, the counts start over
constexpr uint32_t kDropAfter = 40;
constexpr double kMergeRestMs = 5000.0;
constexpr uint32_t kMergeRests = 24;  // two minutes of nothing but wrong ones

// Which textures the copies came from and how well each matched what the game shows, for the next line in HSF.log.
struct OriginCount {
    HudSource source = HudSource::none;
    CopyOrigin origin;
    uint32_t good = 0, bad = 0;
    float low = 1.0f, high = 0.0f, sum = 0.0f;
};
constexpr size_t kOrigins = 12;
std::vector<OriginCount> g_origins;
void count_origin(HudSource source, const CopyOrigin& origin, bool within, float coverage) {
    OriginCount* c = nullptr;
    for (OriginCount& o : g_origins)
        if (o.source == source && o.origin == origin) c = &o;
    if (!c) {
        if (g_origins.size() >= kOrigins) return;
        c = &g_origins.emplace_back();
        c->source = source;
        c->origin = origin;
    }
    ++(within ? c->good : c->bad);
    c->low = std::min(c->low, coverage);
    c->high = std::max(c->high, coverage);
    c->sum += coverage;
}
void log_origins() {
    for (const OriginCount& o : g_origins)
        logf(Log::info, "HUD copies: %s, texture %llx (layer %llx, state 0x%X, last thread %u): %u match, %u over the limit; %.1f%% to %.1f%% of the screen differs, %.1f%% on average",
             hud_source_name(o.source), static_cast<unsigned long long>(o.origin.texture), static_cast<unsigned long long>(o.origin.layer), o.origin.state, o.origin.thread, o.good, o.bad,
             o.low * 100.0f, o.high * 100.0f, o.sum * 100.0f / float(std::max(1u, o.good + o.bad)));
    g_origins.clear();
}

void judge_copy(HudSource source, bool within, float coverage) {
    const int i = int(source);
    if (i <= 0 || i >= int(HudSource::streamline) || g_copy_dropped[i].load()) return;
    ++(within ? g_copy_good : g_copy_bad)[i];
    if (source != HudSource::pattern_merge && within && g_copy_good[i] >= kDropAfter) g_other_proven = true;
    if (source == HudSource::pattern_merge && within) {
        g_merge_was_good = true;
        g_copy_bad[i] = 0;
    }
    if (source != HudSource::pattern_merge && g_copy_good[i] >= kGoodStretch && g_copy_bad[i] * 4 < g_copy_good[i]) {
        static int proven_logs = 0;
        if (g_copy_skip[i].load() > 0 && proven_logs++ < 6)
            logf(Log::info, "HUD: %s matches when copied after %d alpha-blended draw(s)", hud_source_name(source), g_copy_skip[i].load());
        g_copy_rests[i] = g_copy_mixed[i] = 0;
        g_copy_good[i] = g_copy_bad[i] = 0;
        return;
    }
    if (g_copy_bad[i] < kDropAfter || (source != HudSource::pattern_merge && g_copy_bad[i] <= g_copy_good[i])) return;
    if ((source == HudSource::pattern_backbuffer || source == HudSource::pattern_final) && g_copy_good[i] == 0) {
        const int skip = g_copy_skip[i].load();
        if (skip < kMaxCopySkip) {
            g_copy_skip[i] = skip + 1;
            g_copy_bad[i] = 0;
            static int logs = 0;
            if (logs++ < 12)
                logf(Log::info, "HUD: %s differs in %.0f%% of the screen for %u frames: the next copy comes after %d alpha-blended draw(s) instead of %d "
                     "(the first ones may be a screen effect, not the HUD)", hud_source_name(source), coverage * 100.0f, kDropAfter, skip + 1, skip);
            return;
        }
        g_copy_skip[i] = 0;  // none matched: back to the first draw, and rest
    }
    if (source != HudSource::pattern_merge) {
        g_copy_mixed[i] = g_copy_good[i] > 0 ? g_copy_mixed[i] + 1 : 0;
        if (g_copy_mixed[i] < kMixedDrop && ++g_copy_rests[i] < kMergeRests) {
            g_copy_good[i] = g_copy_bad[i] = 0;
            g_copy_rest_until[i] = qpc_now() + int64_t(kMergeRestMs / 1000.0 * double(qpc_freq()));
            static int logs = 0;
            if (logs++ < 10)
                logf(Log::info, "HUD: %s differs in %.0f%% of the screen for %u frames (a loading screen, a menu, or the wrong picture): the next try in %.0f s",
                     hud_source_name(source), coverage * 100.0f, kDropAfter, kMergeRestMs / 1000.0);
            return;
        }
    }
    if (source == HudSource::pattern_merge && (g_merge_was_good || ++g_merge_rests < kMergeRests)) {
        g_copy_bad[i] = 0;
        g_merge_rest_until = qpc_now() + int64_t(kMergeRestMs / 1000.0 * double(qpc_freq()));
        static int logs = 0;
        if (logs++ < 10)
            logf(Log::info, "HUD: %s differs in %.0f%% of the screen for %u frames (a menu, or the wrong picture): the next try in %.0f s", hud_source_name(source), coverage * 100.0f,
                 kDropAfter, kMergeRestMs / 1000.0);
        return;
    }
    g_copy_dropped[i] = true;
    logf(Log::info, "HUD: %s does not match what the game shows (%u of %u frames differ in more than %.0f%% of the screen, the last in %.0f%%): not used any more this run",
         hud_source_name(source), g_copy_bad[i], g_copy_bad[i] + g_copy_good[i], g_settings.hud_max_coverage * 100.0f, coverage * 100.0f);
}
constexpr float kRealHud = 0.005f;  // less: no HUD at all (or the "HUD-less" picture is the finished frame)
uint64_t g_big_ui_until = 0;        // (frame) Frame Warp pauses: a menu or another large UI on screen
// Failure brake (after MFGAdaUnlock-RenoDx's Frame Warp, MIT): the last 32 pictures that should have been warped, a bit set for each failure.
// 6 or more failures pause Frame Warp for 1 second instead of showing broken pictures.
uint32_t g_fail_bits = 0;
int64_t g_brake_until = 0;
uint64_t g_brakes = 0;
// HUD safety net: the last 32 FG HUD masks, a bit set for each one with a soft change over more than kNetShare of the screen. 3 or more hold the
// net (no HUD cut-out) for 3 seconds, so the HUD does not switch between held and warped from picture to picture.
uint32_t g_soft_bits = 0;
int64_t g_soft_until = 0;
bool g_latewarp_dll = false;
float g_game_fps = 0.0f, g_picture_fps = 0.0f;

thread_local bool t_want_native_list = false;
thread_local ID3D12GraphicsCommandList* t_native_list = nullptr;

std::atomic<int64_t> g_mouse_moved{0};  // when the mouse last moved (QPC, latch thread)
std::atomic<int> g_turn_source{0};      // 1 mouse, 2 game camera, 3 both
std::atomic<uint64_t> g_fg_braked{0};       // FG turns held back by the reversal brake (brake_reversal), since the last log
std::atomic<uint64_t> g_fg_mouse_views{0};  // FG pictures turned to the newest mouse (fg_mouse_view), since the last log

// Why a picture was shown without a turn while frame generation runs (game_target). HSF.log counts them, and tells each stretch of them on its own line.
enum class Miss : uint8_t { none, no_marker, group_size, extra_picture, no_previous, no_current, character_depth, camera_previous, camera_current, camera_picture, cut, time_zero, time_long, count };
const char* miss_name(Miss m) {
    switch (m) {
    case Miss::no_marker: return "no frame number";
    case Miss::group_size: return "group size not known yet";
    case Miss::extra_picture: return "more pictures than the group should have";
    case Miss::no_previous: return "frame before is missing";
    case Miss::no_current: return "this frame has no camera model";
    case Miss::character_depth: return "no matching depth for the character";
    case Miss::camera_previous: return "no camera for the frame before";
    case Miss::camera_current: return "no camera for this frame";
    case Miss::camera_picture: return "no camera for this picture";
    case Miss::cut: return "camera cut or zoom";
    case Miss::time_zero: return "camera times out of order";
    case Miss::time_long: return "more than 100 ms between the cameras";
    default: return "none";
    }
}

// Snapshot the marker once per present. The render thread can advance while ReShade runs.
// Generated pictures precede the rendered one (chasmlol's reflex2-framewarp-reshade, MIT).
struct FgState {
    bool on = false, by_index = false;
    int64_t started = 0;
    uint32_t index = 0;
    fg::Cadence cadence;
    fg::Menu menu;
    CamParams prev, current;
    camera::FrameCam direct_camera;  // pinned for the remaining presents of this Reflex group
    bool prev_ok = false, current_ok = false;
    uint64_t made = 0, own = 0, unknown = 0, unmatched = 0, composed = 0, see_through = 0, sizes[8] = {};
    uint64_t named = 0;  // pictures whose frame Streamline itself told
    uint64_t recovered = 0, untimed = 0, paired_depth = 0, protected_pictures = 0, carried = 0, filled = 0;
    uint32_t step = 0;  // how far the frame number moved at the last new group: 1 is normal
    uint64_t misses[size_t(Miss::count)] = {}, runs = 0, big_ui = 0;
    uint64_t masks = 0, differences = 0, rejected = 0, lost = 0;
    // Pixels that differ from the HUD-less picture but not like a HUD (kCoverage's wide count): their share of the screen.
    double wide_sum = 0.0;
    float wide_max = 0.0f;
    uint64_t wide_n = 0, wide_frames = 0;
    uint64_t soft_composed = 0;  // composite passes with the HUD safety net on
    // Copies right after the game's HUD draw (capture_with_hud), and HUD masks made from them and the HUD-less copy.
    uint64_t pair_masks = 0;
    // The HUD-less tag of a group's game frame, looked for at the group's first picture: found there, not tagged yet,
    // only newer frames tagged; found at a later picture of the group. Pictures that kept the HUD in place with an
    // earlier frame's mask, and pictures warped together with their HUD.
    uint64_t tag_first = 0, tag_not_yet = 0, tag_newer = 0, tag_late = 0, tag_copied = 0, reused = 0, bare = 0;
} g_fg;

// A group's game frame may lack its own tags (see pick_fg_tag): the HUD-less picture, HUD mask and depth of the
// frame before (or the one before that) stand in.
constexpr uint32_t kFgReuse = 2;
// A HUD-less picture that differs from its frame this softly over more of the screen than this was taken before something
// changed the colours (DLSS 5 in RenoDX): the see-through HUD is off for that mask (ps_compose, same share).
constexpr float kWideShare = 0.02f;
// The HUD safety net needs a soft change over more of the screen than this (ps_compose, same share). A HUD's own see-through panels and glows
// reach 3 to 19% (2026-12-20, BLACKTAIL: at 2% the net held off the HUD cut-out in nearly every picture, so the HUD moved), DLSS 5 in RenoDX
// about 48% (AC Shadows).
constexpr float kNetShare = 0.25f;
constexpr double kDifferenceLifetimeMs = 250.0;  // never carry a difference mask through a long pause
// The game may tag a frame a little after its Reflex present marker: the first pictures of a group may still take it.
constexpr uint32_t kFgLatePlaces = 2;

void bury(ComPtr<ID3D12Resource>&& r);
void drop_overlay();
void drop_foreign();
void log_guesses();

void track_fg() {
    const int64_t last_fg = hooks::g_info.fg_qpc.load();
    const bool on = ms_since(last_fg) < 1000.0;
    if (on != g_fg.on) {
        if (!on) {
            // Retain fresh game tags that arrived during the NGX activity timeout.
            std::lock_guard<std::mutex> lock(g_tags_mutex);
            g_snapshot_depth_qpc = 0;
            for (auto* ring : {&g_tags_hudless, &g_tags_depth, &g_tags_motion, &g_tags_ui, &g_tags_alpha, &g_tags_hud_pic})
                for (auto& e : ring->e) {
                    if (e.snapshot) bury(std::move(e.res));
                    if (e.snapshot || e.qpc <= last_fg || ms_since(e.qpc) > 100.0) e = {};
                }
            drop_foreign();
        }
        g_fg = {};
        g_fg.on = on;
        if (on) g_fg.started = qpc_now();
        g_big_ui_until = g_hud_untrusted_until = 0;
        g_last_coverage = -1.0f;
        g_frame.color_ok = g_frame.depth_ok = g_frame.character_ok = g_frame.last_ui_ok = false;
        g_frame.scene_tag = g_frame.color_time = 0;
        g_frame.previous_ok = false;
        std::fill_n(g_hud_proven, kHudSources, false);
        g_frame.depth_pivot = {};
        g_frame.protection = {};
        for (Slot& s : g_dev.slots) {
            s.stats_pending = false;
            s.probe_qpc = 0;
        }
        logf(Log::info, "frame generation: interpolation evaluations %s", on ? "active" : "stopped");
    }
    g_fg.by_index = hooks::present_frame(g_fg.index, on);
    if (!on) return;
    if (g_fg.by_index && hooks::picture_named()) ++g_fg.named;
    auto& cadence = g_fg.cadence;
    // A missing or discontinuous marker breaks the identity of cached HUD data.
    // An indexed tag can still be picked up when the next marker arrives.
    if (!g_fg.by_index || !cadence.have_index || (g_fg.index != cadence.index && g_fg.index != cadence.index + 1)) {
        g_fg.menu = {};
        g_big_ui_until = 0;
        g_frame.last_ui_ok = g_frame.previous_ok = g_frame.color_ok = false;
    }
    if (!g_fg.by_index) {
        cadence = {};
        g_fg.prev_ok = g_fg.current_ok = false;
        g_fg.direct_camera = {};
        ++g_fg.lost;
    } else {
        if (!cadence.have_index || g_fg.index != cadence.index) {
            g_fg.direct_camera = {};
            g_fg.step = cadence.have_index ? g_fg.index - cadence.index : 0;
            g_fg.prev_ok = g_fg.current_ok && cadence.have_index && g_fg.index == cadence.index + 1;
            if (g_fg.prev_ok) g_fg.prev = g_fg.current;
            g_fg.current_ok = false;
        }
        const uint32_t count = cadence.next(g_fg.index);
        if (count) ++g_fg.sizes[std::min<uint32_t>(count, 7)];
        if (cadence.generated()) ++g_fg.made;
        else if (cadence.original()) ++g_fg.own;
        else ++g_fg.unknown;
    }
    static int64_t last_log = 0;
    if (ms_since(last_log) > 10000.0) {
        last_log = qpc_now();
        logf(Log::info, "frame generation: %llu warps held back by the reversal brake; %llu turned to the newest mouse from the group's real frame%s; the mouse %s the camera",
             (unsigned long long)g_fg_braked.exchange(0), (unsigned long long)g_fg_mouse_views.exchange(0),
             g_settings.fg_newest_mouse ? "" : " (Reflex2FgNewestMouse=0)", camera::follows_mouse() == 1 ? "turns" : camera::follows_mouse() == 0 ? "does not turn" : "not judged yet for");
        logf(Log::info,
             "frame generation: groups 1/2/3/4/5/6/7+ = %llu/%llu/%llu/%llu/%llu/%llu/%llu, estimate %ux; "
             "generated %llu, original %llu, unknown %llu, no marker %llu, missing previous camera %llu; "
             "HUD masks: native %llu, difference %llu, over limit %llu, composite passes %llu; "
             "HUD-less tag at a group's first picture: found %llu, not tagged yet %llu, only newer frames tagged %llu, "
             "found at a later picture %llu, matched temporary copies %llu; "
             "pictures with an earlier frame's HUD mask %llu, without HUD separation %llu",
             (unsigned long long)g_fg.sizes[1], (unsigned long long)g_fg.sizes[2], (unsigned long long)g_fg.sizes[3],
             (unsigned long long)g_fg.sizes[4], (unsigned long long)g_fg.sizes[5], (unsigned long long)g_fg.sizes[6],
             (unsigned long long)g_fg.sizes[7], cadence.size, g_fg.made, g_fg.own, g_fg.unknown, g_fg.lost, g_fg.unmatched,
             g_fg.masks, g_fg.differences, g_fg.rejected, g_fg.composed, g_fg.tag_first, g_fg.tag_not_yet, g_fg.tag_newer,
             g_fg.tag_late, g_fg.tag_copied, g_fg.reused, g_fg.bare);
        logf(Log::info, "FG HUD: %llu of %llu composite passes asked for the see-through HUD%s (the GPU holds a mask solid where its pair differs "
             "softly, see the next line); %llu of %llu HUD masks from the copy right after the HUD draw (%llu such copies), exact with a mod in the "
             "final pass%s", (unsigned long long)g_fg.see_through, (unsigned long long)g_fg.composed,
             g_settings.see_through_hud ? "" : " (Reflex2SeeThroughHud=0)", (unsigned long long)g_fg.pair_masks,
             (unsigned long long)g_fg.differences, (unsigned long long)g_pair_copies.exchange(0),
             g_settings.hud_pair ? "" : " (Reflex2HudPair=0)");
        g_fg.pair_masks = 0;
        g_fg.see_through = 0;
        logf(Log::info, "FG HUD safety net: %llu of %llu composite passes without a HUD cut-out (the HUD moves with the warp) because the picture "
             "changes softly after the HUD-less copy (DLSS 5 in RenoDX's present mode)%s; %llu warp pauses after failures%s",
             (unsigned long long)g_fg.soft_composed, (unsigned long long)g_fg.composed,
             g_settings.hud_safety_net ? "" : " (Reflex2HudSafetyNet=0)", (unsigned long long)g_brakes, g_settings.warp_brake ? "" : " (Reflex2Brake=0)");
        g_fg.soft_composed = 0;
        if (g_fg.wide_n)
            logf(Log::info, "FG HUD pair: on average %.2f%% of the screen (at most %.2f%%) differs from the HUD-less picture softly, not like a HUD, "
                 "and is no longer taken for HUD; %llu of %llu masks over %.0f%% (see-through HUD off for those). High numbers: something "
                 "changes the colours after HSF's HUD-less copy (DLSS 5 in RenoDX)",
                 100.0 * g_fg.wide_sum / double(g_fg.wide_n), 100.0 * g_fg.wide_max, (unsigned long long)g_fg.wide_frames,
                 (unsigned long long)g_fg.wide_n, 100.0 * kWideShare);
        log_origins();
        log_guesses();
        logf(Log::info, "FG pictures: recovered previous camera for %llu groups, %llu pictures without a safe correction, "
             "%llu with matched depth, %llu with character protection, %llu numbered by Streamline, %llu with depth moved to where they were drawn, %llu filled from the game's frame", g_fg.recovered, g_fg.untimed,
             g_fg.paired_depth, g_fg.protected_pictures, g_fg.named, g_fg.carried, g_fg.filled);
        if (g_fg.untimed || g_fg.big_ui) {
            char why[512] = "";
            size_t used = 0;
            for (size_t i = 1; i < size_t(Miss::count); ++i) {
                if (!g_fg.misses[i] || used >= sizeof(why)) continue;
                const int n = std::snprintf(why + used, sizeof(why) - used, "%s%s %llu", used ? ", " : "", miss_name(Miss(i)), (unsigned long long)g_fg.misses[i]);
                if (n > 0) used += size_t(n);
            }
            logf(Log::info, "FG pictures without a turn: %llu in %llu stretches: %s; shown as drawn for a menu or other large UI %llu",
                 (unsigned long long)g_fg.untimed, (unsigned long long)g_fg.runs, used ? why : "none", (unsigned long long)g_fg.big_ui);
        }
        std::memset(g_fg.misses, 0, sizeof(g_fg.misses));
        g_fg.runs = g_fg.big_ui = 0;
        g_fg.recovered = g_fg.untimed = g_fg.paired_depth = g_fg.protected_pictures = g_fg.carried = g_fg.filled = 0;
        std::memset(g_fg.sizes, 0, sizeof(g_fg.sizes));
        g_fg.made = g_fg.own = g_fg.unknown = g_fg.lost = g_fg.unmatched = g_fg.composed = 0;
        g_fg.masks = g_fg.differences = g_fg.rejected = 0;
        g_fg.wide_sum = 0.0;
        g_fg.wide_max = 0.0f;
        g_fg.wide_n = g_fg.wide_frames = 0;
        g_fg.tag_first = g_fg.tag_not_yet = g_fg.tag_newer = g_fg.tag_late = g_fg.tag_copied = g_fg.reused = g_fg.bare = 0;
    }
}

void bury(ComPtr<ID3D12Resource>&& r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(g_grave_mutex);
    g_grave.emplace_back(g_presents.load() + 16, std::move(r));
}

void dig(uint64_t now) {
    std::lock_guard<std::mutex> lock(g_grave_mutex);
    g_grave.erase(std::remove_if(g_grave.begin(), g_grave.end(), [now](const auto& e) { return e.first <= now; }), g_grave.end());
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dev.cpu0;
    c.ptr += SIZE_T(i) * g_dev.inc;
    return c;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_dev.gpu0;
    g.ptr += UINT64(i) * g_dev.inc;
    return g;
}
D3D12_CPU_DESCRIPTOR_HANDLE rtv_at(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dev.rtv0;
    c.ptr += SIZE_T(i) * g_dev.rtv_inc;
    return c;
}

void write_srv(UINT at, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g_dev.dev->CreateShaderResourceView(r, &d, cpu_at(at));
}
void write_srv_raw(UINT at, ID3D12Resource* r, UINT bytes) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.NumElements = bytes / 4;
    d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    g_dev.dev->CreateShaderResourceView(r, &d, cpu_at(at));
}
void write_uav(UINT at, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu_at(at));
}
void write_uav_raw(UINT at, ID3D12Resource* r, UINT bytes) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = bytes / 4;
    d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g_dev.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu_at(at));
}

ComPtr<ID3D12Resource> make_texture(uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                    const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_dev.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        logf(Log::error, "could not create a %ux%u texture (format %d): 0x%08X", w, h, int(f), unsigned(hr));
        return nullptr;
    }
    r->SetName(name);
    return r;
}

ComPtr<ID3D12Resource> make_buffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                   const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_dev.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        logf(Log::error, "could not create a buffer: 0x%08X", unsigned(hr));
        return nullptr;
    }
    r->SetName(name);
    return r;
}

// Creates a command list through the NGX device and finds the native list behind it (ReShade reports
// it in init_command_list, see Warp::on_init_command_list).
HRESULT make_list(ID3D12CommandAllocator* allocator, ComPtr<ID3D12GraphicsCommandList>& list, ID3D12CommandList*& exec) {
    t_want_native_list = true;
    t_native_list = nullptr;
    HRESULT hr = g_dev.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    t_want_native_list = false;
    if (FAILED(hr)) return hr;
    if (g_dev.proxy) {
        if (!t_native_list) return E_NOINTERFACE;
        exec = t_native_list;
    } else {
        exec = list.Get();
    }
    list->Close();
    return S_OK;
}

void wait_fence(ID3D12Fence* fence, HANDLE event, uint64_t value, DWORD ms) {
    if (!fence || !event || fence->GetCompletedValue() >= value) return;
    if (SUCCEEDED(fence->SetEventOnCompletion(value, event))) WaitForSingleObject(event, ms);
}
void wait_idle() { wait_fence(g_dev.fence.Get(), g_dev.fence_event, g_dev.fence_next, 2000); }

// ----------------------------------------------------------------------------------------------------
// Late-latch thread: rewrites the camera matrix of every frame still waiting for the GPU.
// ----------------------------------------------------------------------------------------------------

HANDLE g_latch_thread = nullptr;
std::atomic<bool> g_latch_stop{false};

// The mouse is in use: it moved within the last 150 ms.
bool mouse_in_use(int64_t now) {
    const int64_t moved = g_mouse_moved.load();
    return moved && now - moved < qpc_freq() * 150 / 1000;
}

bool first_person();

// A camera that turns around itself is warped for its movement too. A third-person camera follows its character, which a warp for the camera's movement treats as
// scenery: the character would slide back and jump forward with each picture. So it only turns, around the character.
bool movement_warped() { return g_settings.warp_movement && (g_settings.warp_movement_third_person || first_person()); }

View limit_game_view(const CamParams& c, View v, bool fg, float phase = 1.0f, bool smooth_pan = false);

// A direct evaluation is timestamped at rendering, not at input sampling. Its mouse tail
// can be empty, or contain the start of a different turn. Use only the part that agrees
// with the observed direction, and only to refine the extrapolated part of the turn.
float direct_tail_gain(const camera::Motion& m, float yaw, float pitch) {
    const float x = m.predicted_yaw, y = m.predicted_pitch;
    const float speed2 = x * x + y * y, dot = x * yaw + y * pitch;
    if (!(speed2 > 1e-10f && dot > 0 && dot * dot >= 0.75f * speed2 * (yaw * yaw + pitch * pitch))) return 0;
    const float ratio = dot / speed2;
    if (!(ratio > 0.25f && ratio < 2.0f)) return 0;
    return (ratio - 1.0f) * 0.125f;
}

// Both presentation modes use the game's camera for controller turns and movement.
bool camera_view_at(CamParams& c, int64_t aim, int64_t now, bool mouse, bool move, View& v, bool in_game = false,
                    float* phase = nullptr, int64_t live_x = 0, int64_t live_y = 0, bool* smooth_pan = nullptr) {
    camera::Motion m;
    camera::MotionOptions options;
    options.in_game = in_game;
    options.orbit = c.direct || c.grouped ? c.orbit : 0.0f;
    options.fit_local = c.direct && c.depth && c.orbit == 0 && g_settings.pivot_mode == 0;
    options.depth_pivot = c.depth_pivot;
    options.smooth_picture = phase && c.character_mask;
    options.careful = c.grouped;
    if (!camera::motion_at(aim, c.base, c.direct || !mouse, m, options)) return false;
    if (m.local_orbit > 0) c.orbit = m.local_orbit;
    if (phase) *phase = m.phase;
    if (smooth_pan) *smooth_pan = m.sampled || m.steady;
    v.valid = true;
    v.sampled = m.sampled;
    v.yaw = m.yaw;
    v.pitch = m.pitch;
    v.guess = {m.guessed, m.yaw, m.pitch, m.free_yaw, m.free_pitch, m.held_yaw, m.held_pitch, m.by_input, m.hold_turn, m.hold_mouse, m.hold_stick, aim, m.known};
    // If translation didn't fit the observed turn, adding its residual back
    // can cancel the depth-derived orbit. Keep straight travel and fade it out on turns.
    if (move) {
        const float travel = c.depth_pivot && m.phase > 0
            ? std::clamp(1.0f - std::hypot(v.yaw, v.pitch) * 160.0f / m.phase, 0.0f, 1.0f) : 1.0f;
        for (int i = 0; i < 3; ++i) v.eye[i] = m.move[i] * travel;
    }
    if (!move || c.direct || c.grouped) add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    int source = 2;
    int64_t x0, y0, x1, y1;
    if (mouse && aim > m.known && camera::mouse_at(m.known, x0, y0)) {
        if (aim >= now || !camera::mouse_at(aim, x1, y1)) {
            if (in_game) {
                x1 = live_x;
                y1 = live_y;
            } else g_input.read(x1, y1);
        }
        float dx = float(x1 - x0) * c.yaw_per_count, dy = float(y1 - y0) * c.pitch_per_count;
        if (c.direct) {
            const float gain = direct_tail_gain(m, dx, dy);
            dx = m.predicted_yaw * gain;
            dy = m.predicted_pitch * gain;
        }
        const float yaw1 = v.yaw + dx;
        const float pitch1 = v.pitch + dy;
        add_orbit(c, v.yaw, v.pitch, yaw1, pitch1, v.eye);
        v.yaw = yaw1;
        v.pitch = pitch1;
        if (dx != 0 || dy != 0) source = 3;
    }
    g_turn_source.store(source, std::memory_order_relaxed);
    return true;
}

View game_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y, float phase = 1.0f);

// Interpolated pictures and unindexed DLSS cameras have uncertain scene timing. Limit the
// exposed edge at a distant plane, with a separate budget for translation at the pivot.
View limit_game_view(const CamParams& c, View v, bool fg, float phase, bool smooth_pan) {
    const bool limited = fg || c.direct;
    if (!std::isfinite(v.yaw) || !std::isfinite(v.pitch) || !finite_matrix(v.eye)) return {};
    // A rotation without the paired depth would briefly move a previously pinned subject.
    if (c.missing_subject_depth) return View{0, 0, {}, v.valid, v.sampled};
    const float tan_y = std::tan(c.vfov * 0.5f), tan_x = tan_y * c.aspect;
    // With no paired depth even a pure rotation drags the whole foreground across the screen.
    const float fraction = !c.direct ? 0.025f : c.depth ? 0.018f : 0.0025f;
    // Spread the same finite correction across the picture's refreshes. Otherwise
    // a fast pan spends the entire budget on the first one and repeats until the next picture.
    if (phase <= 0) return View{0, 0, {}, v.valid, v.sampled};
    const auto limit = [&](float tangent, float budget) {
        const float edge = budget * 2.0f * tangent / (1.0f + tangent * tangent);
        return limited ? std::min(c.max_angle, edge) * phase : c.max_angle;
    };
    // A fixed one-degree budget leaves a conspicuous jump on the next game
    // picture. Spend more at the sides only on a protected, continuous pan.
    const bool pan = smooth_pan && !fg && c.direct && c.depth && c.character_mask && c.orbit >= kThirdPersonPivot;
    const float yaw_limit = limit(tan_x, pan ? 0.072f : fraction), pitch_limit = limit(tan_y, fraction);
    if (!(yaw_limit > 0 && pitch_limit > 0)) return {};
    const float k = 1.0f / std::max({1.0f, std::fabs(v.yaw) / yaw_limit, std::fabs(v.pitch) / pitch_limit});
    if (!limited && k == 1.0f) return v;
    // Remove the original orbit, then rebuild it at the limited angles. Clamping just the turn
    // would still translate the camera by the entire unclamped orbit.
    add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
    float scale = k;
    if (limited) {
        const float dist = std::max(c.orbit, 10.0f * c.near_o);
        const float max_shift = c.direct && !c.depth ? 0.0f : (c.direct ? 0.015f : 0.03f) * dist * std::min(tan_x, tan_y) * phase;
        const float length = std::sqrt(v.eye[0] * v.eye[0] + v.eye[1] * v.eye[1] + v.eye[2] * v.eye[2]);
        if (length > max_shift) scale = std::min(scale, max_shift / length);
    }
    // A large independent translation must never suppress a valid turn.
    v.yaw *= k;
    v.pitch *= k;
    for (float& d : v.eye) d *= scale;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return v;
}

// With FG every picture turns to the newest mouse (Reflex2Warp v0.7.4, MIT, after chasmlol's reflex2-framewarp-reshade): the turn from the camera drawn on
// this picture to its group's real frame, plus the mouse since that frame read its input. Only while the mouse turns the camera and the real frame's
// mouse reference is known; else the picture advances along the game's camera by one FG interval (game_view).
bool fg_uses_mouse(int64_t now, const GameTarget& target, int64_t x, int64_t y) {
    const auto& r = target.real;
    return r.qpc && camera::follows_mouse() == 1 &&
           (mouse_in_use(now) || std::abs(double(x) - double(r.x)) + std::abs(double(y) - double(r.y)) >= 3);
}

// How much of the screen's width a turn may expose at an edge.
float edge_angle(float tangent, float fraction) { return fraction * 2.0f * tangent / (1.0f + tangent * tangent); }

float edge_budget(const CamParams& c) {
    if (c.direct) return c.depth ? 0.018f : 0.0025f;
    return c.depth && c.base.ok ? 0.04f : 0.025f;
}

// No camera history or game calls: this runs again just before the GPU runs the warp (latch_slot), with the counts read then.
View fg_mouse_view(int64_t now, const CamParams& c, const GameTarget& target, int64_t x, int64_t y) {
    const auto& r = target.real;
    if (!c.base.ok || !r.qpc || c.missing_subject_depth || !(c.max_angle > 0)) return {};
    const int64_t floor = c.base.t;
    camera::MouseTravel travel;
    if (now <= floor || !camera::mouse_window(std::min(floor, r.start), now, true, x, y, travel)) return View{0, 0, {}, true, false};
    const float ty = std::tan(c.vfov * 0.5f);
    const float budget = edge_budget(c);
    const float yaw_cap = std::min(c.max_angle, edge_angle(ty * c.aspect, budget));
    const float pitch_cap = std::min(c.max_angle, edge_angle(ty, budget));
    if (!(yaw_cap > 0 && pitch_cap > 0)) return {};
    // The net turn picks the direction. Scale it by the distance the mouse travelled since this picture, both legs of a reversal included: clipping each
    // report on its own makes the output swing back and forth as the picture's camera moves on. Without history back to the picture's input only the
    // net angle is known.
    const bool split = travel.has_start && now > r.qpc;
    const auto turn = [split](float to_real, int64_t value, int64_t reference, float per_count, double distance, float cap) {
        const float tail = float(double(value) - double(reference)) * per_count;
        const float angle = to_real + tail;
        const float extent = split ? std::fabs(to_real) + std::fabs(tail) : std::fabs(angle);
        const float path = std::max(extent, float(distance) * std::fabs(per_count));
        return path > cap ? angle * (cap / path) : angle;
    };
    View v{turn(r.yaw, x, r.x, c.yaw_per_count, travel.x, yaw_cap), turn(r.pitch, y, r.y, c.pitch_per_count, travel.y, pitch_cap), {}, true, false};
    if (!std::isfinite(v.yaw) || !std::isfinite(v.pitch)) return {};
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    g_turn_source.store(1, std::memory_order_relaxed);
    ++g_fg_mouse_views;
    return v;
}

// The reversal brake (Reflex2Warp v0.7.4, MIT), on the turn one FG interval ahead: a turn that would expose more than the edge allows is scaled by the
// distance the mouse travelled since the picture's input, both legs of a reversal included, not by its net turn alone. Scaling each picture by its own
// net turn makes the output swing back and forth when the mouse changes direction.
View brake_reversal(const CamParams& c, View v, int64_t aim) {
    if (!v.valid || !c.base.ok || aim <= c.base.t || !std::isfinite(v.yaw) || !std::isfinite(v.pitch)) return v;
    int64_t x = 0, y = 0;
    camera::MouseTravel travel;
    if (!camera::mouse_window(c.base.t, aim, false, x, y, travel) || !travel.has_start) return v;
    const float ty = std::tan(c.vfov * 0.5f);
    const float budget = !c.direct ? 0.025f : c.depth ? 0.018f : 0.0025f;  // as limit_game_view
    const float yaw_cap = std::min(c.max_angle, edge_angle(ty * c.aspect, budget));
    const float pitch_cap = std::min(c.max_angle, edge_angle(ty, budget));
    if (!(yaw_cap > 0 && pitch_cap > 0)) return v;
    const auto scale = [](float angle, double distance, float per_count, float cap) {
        const float path = std::max(std::fabs(angle), float(distance) * std::fabs(per_count));
        return path > cap ? cap / path : 1.0f;
    };
    const float ky = scale(v.yaw, travel.x, c.yaw_per_count, yaw_cap), kp = scale(v.pitch, travel.y, c.pitch_per_count, pitch_cap);
    if (ky == 1.0f && kp == 1.0f) return v;
    add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
    v.yaw *= ky;
    v.pitch *= kp;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    ++g_fg_braked;
    return v;
}

View game_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y, float phase) {
    if (c.direct && g_settings.follow_game_camera && !c.base.ok) return {};
    const bool fg = target.lead > 0;
    if (fg && g_settings.fg_newest_mouse && fg_uses_mouse(now, target, x, y)) return fg_mouse_view(now, c, target, x, y);
    // FG already contains a fraction of the camera turn. Appending the live
    // mouse tail to a delayed group can apply a different turn to its last picture.
    const bool mouse = !fg && (x != c.ref_x || y != c.ref_y) &&
                       (mouse_in_use(now) || std::abs(x - c.ref_x) + std::abs(y - c.ref_y) >= 3) &&
                       camera::follows_mouse() == 1;
    // Bound the target from this picture's own timestamp, even if another
    // evaluation arrives while its command list is waiting for the GPU.
    if (target.follow && c.base.ok && (c.direct || fg || !mouse)) {
        if (c.direct && now - c.base.t > qpc_freq() / 10) return {};
        const int64_t lead = fg ? target.lead : c.direct ? qpc_freq() * 16 / 1000 : 0;
        // With FG every picture aims one FG interval past its own camera, also when that is still ahead of now (2026-12-20, slow-move trace in
        // RE Village: a real picture is warped about 9 ms after its camera, so stopping at now turned it 9 ms ahead while its generated neighbour
        // turned 12.5 ms; the pictures on screen then stepped 9 and 16 ms of the turn in turn, a skip on slow, smooth pans). Past the newest camera
        // the turn is guessed from the mouse, which the game answers about 20 ms late, so the few ms ahead are already known.
        const int64_t aim = fg ? c.base.t + lead : lead ? std::min(now, c.base.t + lead) : now;
        View v;
        if (!camera_view_at(c, aim, now, mouse, target.move, v, true, nullptr, x, y)) return {};
        v.sampled = v.sampled && fg && aim == c.base.t + target.lead;
        if (fg) v = brake_reversal(c, v, aim);
        return limit_game_view(c, v, fg, phase);
    }
    g_turn_source.store(1, std::memory_order_relaxed);
    bool sampled = false;
    if (fg && c.ref_qpc + target.lead < now && !camera::mouse_at(c.ref_qpc + target.lead, x, y, &sampled)) return {};
    View v = mouse_view(c, x, y);
    v.sampled = sampled;
    return limit_game_view(c, v, fg, phase);
}

// Cheap rejection before sampling. The camera or mouse history must also cover the requested time.
bool game_aim_elapsed(const CamParams& c, const GameTarget& target, int64_t now) {
    if (target.lead <= 0) return false;
    if (g_settings.fg_newest_mouse && target.real.qpc) return false;  // it may turn to the newest mouse (fg_mouse_view): read again just before the GPU runs it
    const int64_t ref = target.follow && c.base.ok ? c.base.t : c.ref_qpc;
    return ref > 0 && now - ref >= target.lead;
}

bool latch_slot(Slot& s, uint64_t done, int64_t now, int64_t x, int64_t y) {
    if (!s.active.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    if (!s.active.load(std::memory_order_relaxed)) return false;
    if (done >= s.fence_value) {
        s.active.store(false, std::memory_order_relaxed);
        g_input_age.add(now, s.latched_qpc, s.input_qpc);  // seen within 0.5 ms of the GPU finishing
        return false;
    }
    const View v = game_view(now, s.cam, s.target, x, y);
    write_matrix_view(s.matrix_ptr, s.cam, v);
    s.latched_qpc = now;
    s.guess = v.guess;
    s.last_view = v;
    return true;
}

// Slow-move trace (2026-12-20, Hunter feels a skip on small, smooth mouse moves in RE Village): once the mouse has moved slowly and evenly for a while,
// one line per warped picture for the next kTracePictures, at most kTraceBursts a run. Each line: the picture, real or generated, the turn the GPU used
// (pixels), whether it was past the game's newest camera, and the mouse. Uneven steps between neighbouring lines show where the skip comes from.
constexpr int kTracePictures = 240;
constexpr int kTraceBursts = 4;
struct SlowTrace {
    int left = 0, bursts = 0;
    int64_t slow_since = 0, last_burst = 0, prev_t = 0;
    double prev_px = 0.0;
    int64_t prev_x = 0;
} g_trace;

void trace_picture(const Slot& s, uint32_t w) {
    const int64_t now = qpc_now(), f = qpc_freq();
    if (g_trace.left <= 0) {
        if (g_trace.bursts >= kTraceBursts || (g_trace.last_burst && now - g_trace.last_burst < 20 * f)) return;
        // Slow and even: 2 to 80 counts in each of the last two 100 ms, the same way, not more than 2.5 times apart.
        int64_t x0, y0, x1, y1, x2, y2;
        if (!camera::mouse_at(now - f / 5, x0, y0) || !camera::mouse_at(now - f / 10, x1, y1) || !camera::mouse_at(now, x2, y2)) return;
        const int64_t a = std::llabs(x1 - x0) + std::llabs(y1 - y0), b = std::llabs(x2 - x1) + std::llabs(y2 - y1);
        const bool slow = a >= 2 && b >= 2 && a <= 80 && b <= 80 && (x1 - x0) * (x2 - x1) + (y1 - y0) * (y2 - y1) > 0 &&
                          std::max(a, b) <= 5 * std::min(a, b) / 2;
        if (!slow) {
            g_trace.slow_since = 0;
            return;
        }
        if (!g_trace.slow_since) g_trace.slow_since = now;
        if (now - g_trace.slow_since < f * 3 / 10) return;
        g_trace.left = kTracePictures;
        g_trace.last_burst = now;
        g_trace.prev_t = 0;
        camera::g_trace_until = now + 4 * f;
        logf(Log::info, "slow-move trace %d of %d: the mouse moves slowly and evenly; one line per warped picture (%d). Columns: present, R real / G generated "
             "(where between the cameras), ms since the last line, route (L late-updated, F fixed), turn used in pixels right/up, step from the line before, "
             "aim past the picture's camera (ms), G guess past the newest camera (ms) or K known, mouse counts at the last update and moved since the line before",
             g_trace.bursts + 1, kTraceBursts, kTracePictures);
        ++g_trace.bursts;
    }
    const CamParams& c = s.cam;
    const View& v = s.last_view;
    const float tan_y = std::tan(c.vfov * 0.5f), tan_x = tan_y * c.aspect;
    const double px = v.valid ? std::tan(double(v.yaw)) / (2.0 * tan_x) * w : 0.0;
    const double py = v.valid ? std::tan(double(v.pitch)) / (2.0 * tan_y) * w / c.aspect : 0.0;
    int64_t mx = 0, my = 0;
    camera::mouse_at(s.latched_qpc, mx, my);
    const auto& g = v.guess;
    char guess[32];
    if (g.on) std::snprintf(guess, sizeof(guess), "G%.1f", g.aim > g.known ? qpc_ms(g.aim - g.known) : 0.0);
    else std::snprintf(guess, sizeof(guess), "K");
    logf(Log::info, "trace %llu %c%.2f +%.1f %c turn %+.2f %+.2f step %+.2f aim %.1f %s mouse %lld %+lld",
         (unsigned long long)s.trace_frame, s.trace_generated ? 'G' : 'R', s.trace_fg_t, g_trace.prev_t ? qpc_ms(s.trace_submit - g_trace.prev_t) : 0.0,
         s.trace_live ? 'L' : 'F', px, py, g_trace.prev_t ? px - g_trace.prev_px : 0.0,
         c.base.ok && g.aim ? qpc_ms(g.aim - c.base.t) : -1.0, guess, (long long)mx, (long long)(g_trace.prev_t ? mx - g_trace.prev_x : 0));
    g_trace.prev_t = s.trace_submit;
    g_trace.prev_px = px;
    g_trace.prev_x = mx;
    if (--g_trace.left == 0) logf(Log::info, "slow-move trace: end");
}

bool latch_once() {
    int64_t x, y;
    g_input.read(x, y);
    const int64_t now = qpc_now();
    camera::record_mouse(now, x, y);
    camera::record_stick(now);
    draw_ahead::Tick(now);
    // Moved, not just nudged: a few counts from where it last moved (sensor noise, a bumped desk stay below).
    static int64_t anchor_x = 0, anchor_y = 0;
    const int64_t moved = (x > anchor_x ? x - anchor_x : anchor_x - x) + (y > anchor_y ? y - anchor_y : anchor_y - y);
    if (moved >= 3) {
        anchor_x = x;
        anchor_y = y;
        g_mouse_moved = now;
    }
    bool any = false;
    if (g_dev.ready.load(std::memory_order_acquire)) {
        const uint64_t done = g_dev.fence->GetCompletedValue();
        for (Slot& s : g_dev.slots) any |= latch_slot(s, done, now, x, y);
    }
    return any;
}

DWORD WINAPI latch_main(void* module) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    while (!g_latch_stop.load()) {
        const bool busy = latch_once();
        LARGE_INTEGER due;
        due.QuadPart = busy ? -5000 : -10000;  // 0.5 ms while a frame waits for the GPU, else 1 ms
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(timer, 20);
        else
            Sleep(1);
    }
    if (timer) CloseHandle(timer);
    if (module) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
    return 0;
}

void start_latch() {
    if (g_latch_thread) return;
    g_latch_stop = false;
    g_latch_thread = start_thread(latch_main);
}

void stop_latch() {
    if (!g_latch_thread) return;
    g_latch_stop = true;
    WaitForSingleObject(g_latch_thread, 2000);
    CloseHandle(g_latch_thread);
    g_latch_thread = nullptr;
}

// ----------------------------------------------------------------------------------------------------
// Latewarp through the game's NGX context
// ----------------------------------------------------------------------------------------------------

int seh_release(int (*fn)(NVSDK_NGX_Handle*), NVSDK_NGX_Handle* h) {
    __try {
        return fn(h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
int seh_destroy(int (*fn)(NVSDK_NGX_Parameter*), NVSDK_NGX_Parameter* p) {
    __try {
        return fn(p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void release_latewarp(bool params_too) {
    const hooks::NgxApi* api = hooks::ngx();
    const bool loaded = GetModuleHandleW(L"_nvngx.dll") || GetModuleHandleW(L"nvngx.dll");
    if (g_lw.handle && api && loaded) {
        std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
        seh_release(api->release_feature, g_lw.handle);
    }
    g_lw.handle = nullptr;
    g_lw.w = g_lw.h = 0;
    g_lw.fixed_failed = false;
    reset_routes();
    if (params_too) {
        if (g_lw.params && api && loaded) {
            std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
            seh_destroy(api->destroy_parameters, g_lw.params);
        }
        g_lw.params = nullptr;
    }
}

// `idle` waits until no submitted work of the calling path uses the feature any more.
bool ensure_latewarp(ID3D12GraphicsCommandList* list, uint32_t w, uint32_t h, void (*idle)()) {
    const hooks::NgxApi* api = hooks::ngx();
    if (!api) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "the game's NGX library is not loaded yet");
        return false;
    }
    if (g_lw.handle && g_lw.w == w && g_lw.h == h) return true;
    if (g_lw.handle) {
        idle();
        release_latewarp(false);
    }
    if (ms_since(g_lw.retry_qpc) < 3000.0) return false;  // after a failure
    g_lw.retry_qpc = qpc_now();
    if (!g_lw.params) {
        NVSDK_NGX_Parameter* p = nullptr;
        int r;
        {
            std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
            r = api->allocate_parameters(&p);
        }
        if (!NVSDK_NGX_SUCCEED(r) || !p) {
            std::snprintf(g_lw.status, sizeof(g_lw.status), "NGX AllocateParameters failed: 0x%08X %s", unsigned(r),
                          ngx_result_hint(unsigned(r)));
            logf(Log::error, "%s", g_lw.status);
            return false;
        }
        g_lw.params = p;
    }
    g_lw.params->Set("Latewarp.Output.Width", w);
    g_lw.params->Set("Latewarp.Output.Height", h);
    NVSDK_NGX_Handle* handle = nullptr;
    int r;
    r = api->create(list, kLatewarpFeature, g_lw.params, &handle);
    if (!NVSDK_NGX_SUCCEED(r) || !handle) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "creating Frame Warp failed: 0x%08X %s", unsigned(r), ngx_result_hint(unsigned(r)));
        if (unsigned(r) != g_lw.last_error) {
            logf(Log::error, "%s", g_lw.status);
            if (unsigned(r) == 0xBAD00004u || unsigned(r) == 0xBAD0000Bu) {
                const bool copied = bring_dll();
                logf(Log::info, "Frame Warp: NGX looks for nvngx_latewarp.dll in the game's DLSS folder: %ls (%s)", dll_folder().c_str(),
                     copied ? "it is there now; HSF tries again, and if NGX still says no, restart the game"
                            : "HSF copies it there from HSF_streamline when it is in HSF_streamline; otherwise put it there and restart the game");
            }
        }
        g_lw.last_error = unsigned(r);
        return false;
    }
    g_lw.handle = handle;
    g_lw.w = w;
    g_lw.h = h;
    g_lw.last_error = 0;
    std::snprintf(g_lw.status, sizeof(g_lw.status), "created (%ux%u)", w, h);
    logf(Log::info, "Frame Warp (Latewarp) created on the game's NGX context, %ux%u", w, h);
    return true;
}

void set_subrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[96];
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
    p->Set(name, w);
    std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
    p->Set(name, h);
}

struct WarpInputs {
    ID3D12Resource* out = nullptr;      // UNORDERED_ACCESS
    ID3D12Resource* hudless = nullptr;  // shader readable
    ID3D12Resource* ui = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* mask = nullptr;
    ID3D12Resource* matrix = nullptr;   // the matrix buffer the GPU reads (late-latched)
    WarpRoute route = WarpRoute::off;
    uint32_t w = 0, h = 0;
};

// Evaluate a candidate only when it could replace a late update. In Auto, a timestamp in the
// past is insufficient: the game can still be computing that pose or the mouse history can be short.
template <typename Sample>
WarpRoute select_route(const CamParams& c, uint32_t height, uint64_t frame, int64_t now, bool can_sample, Sample sample) {
    const int mode = std::clamp(g_settings.clean_warp, 0, 2);
    const bool was_clean = g_lw.routes.begin(mode, frame, now);
    if (!mode) return WarpRoute::off;
    if (g_lw.fixed_failed) return WarpRoute::unsupported;
    // A zero-turn first refresh and its moving repeats must agree on depth edges.
    if (mode == 1 && c.depth && g_settings.follow_game_camera &&
        (c.direct || (c.grouped && c.orbit >= kThirdPersonPivot))) return WarpRoute::stable_depth;
    if (mode == 1 && !can_sample) return WarpRoute::live;
    const View v = sample();
    if (!v.valid) return WarpRoute::invalid;
    if (mode == 1 && !v.sampled) return WarpRoute::live;
    return clean_route(c, v, height, was_clean, g_lw.fixed);
}

// NGX parameters are reused. Clear both directions explicitly so a previous view cannot leak
// into a later evaluation when the camera source changes.
template <typename Params>
void bind_camera(Params* p, ID3D12Resource* matrix, float* cameras) {
    p->Set("Latewarp.MatrixBuffer", cameras ? nullptr : static_cast<void*>(matrix));
    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(cameras));
    p->Set("Latewarp.ViewToClipMatrix", cameras ? static_cast<void*>(cameras + 16) : nullptr);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", cameras ? static_cast<void*>(cameras + 32) : nullptr);
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", cameras ? static_cast<void*>(cameras + 48) : nullptr);
}

bool evaluate_latewarp(ID3D12GraphicsCommandList* list, const WarpInputs& in) {
    const hooks::NgxApi* api = hooks::ngx();
    NVSDK_NGX_Parameter* p = g_lw.params;
    if (!api || !p || !g_lw.handle) return false;
    p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.HudlessColor", in.hudless);
    p->Set("Latewarp.UIColorAlpha", in.ui);
    p->Set("Depth", in.depth);
    p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.NoWarpMask", in.mask);
    p->Set("Output", in.out);
    set_subrect(p, "Latewarp.Output", in.w, in.h);
    set_subrect(p, "Latewarp.HudlessColor", in.w, in.h);
    set_subrect(p, "Latewarp.Depth", in.w, in.h);
    set_subrect(p, "Latewarp.UIColorAlpha", in.ui ? in.w : 0u, in.ui ? in.h : 0u);
    set_subrect(p, "Latewarp.NoWarpMask", in.mask ? in.w : 0u, in.mask ? in.h : 0u);
    set_subrect(p, "Latewarp.Backbuffer", 0u, 0u);
    set_subrect(p, "Latewarp.MV", 0u, 0u);
    bind_camera(p, in.matrix, in.route == WarpRoute::clean ? g_lw.fixed.cameras : nullptr);
    p->Set("Latewarp.DepthInverted", 0u);  // the stand-in depth is constant; a pure rotation does not depend on it
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.FrameID", ++g_lw.frame_id);
    p->Set("Jitter.Offset.X", 0.0f);
    p->Set("Jitter.Offset.Y", 0.0f);
    int r;
    r = api->evaluate(list, g_lw.handle, p);
    if (!NVSDK_NGX_SUCCEED(r)) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "evaluate failed: 0x%08X %s", unsigned(r), ngx_result_hint(unsigned(r)));
        if (unsigned(r) != g_lw.last_error) logf(Log::error, "Frame Warp %s", g_lw.status);
        g_lw.last_error = unsigned(r);
        if (in.route == WarpRoute::clean) {
            // The failed call could have recorded commands. Use a fresh list on the next picture.
            g_lw.fixed_failed = true;
            logf(Log::warning, "Fixed cameras failed, keeping late updates until Frame Warp is recreated");
        }
        return false;
    }
    if (g_lw.last_error) std::snprintf(g_lw.status, sizeof(g_lw.status), "running (%ux%u)", in.w, in.h);
    g_lw.last_error = 0;
    return true;
}

// ----------------------------------------------------------------------------------------------------
// Device objects
// ----------------------------------------------------------------------------------------------------

void teardown() {
    std::unique_lock<std::shared_mutex> dev_lock(g_dev_lock);
    stop_latch();
    wait_idle();
    release_latewarp(true);
    {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        g_frame = Frame{};
        g_hud_latest = -1;
    }
    {
        std::lock_guard<std::mutex> lock(g_tags_mutex);
        g_tags_hudless = TagRing{};
        g_tags_hud_pic = TagRing{};
        g_foreign = ForeignPairs{};
        g_score = HudScoring{};
        g_pieces = ForeignPairs{};
        g_foreign_open = 0;
        g_tags_depth = TagRing{};
        g_tags_motion = TagRing{};
        g_tags_ui = TagRing{};
        g_tags_alpha = TagRing{};
        g_sl_depth_qpc = 0;
        g_snapshot_depth_qpc = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_depth_mutex);
        for (DepthEntry& e : g_depth) e = DepthEntry{};
        g_depth_latest = -1;
        g_fg.direct_camera = {};
        g_fg.prev_ok = g_fg.current_ok = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_grave_mutex);
        g_grave.clear();
    }
    g_dev.ready = false;
    for (Slot& s : g_dev.slots) {
        s.active = false;
        if (s.matrix && s.matrix_ptr) s.matrix->Unmap(0, nullptr);
        s.matrix_ptr = nullptr;
        s.matrix.Reset();
        s.stats.Reset();
        s.readback.Reset();
        s.list.Reset();
        s.allocator.Reset();
        s.exec = nullptr;
        for (auto& h : s.held) h.Reset();
        s.fence_value = 0;
        s.stats_pending = false;
        s.probe_qpc = 0;
    }
    g_dev.pso_depth_copy.Reset();
    g_dev.pso_depth_convert.Reset();
    g_dev.pso_fill.Reset();
    g_dev.pso_coverage.Reset();
    g_dev.pso_foreign_clear.Reset();
    g_dev.pso_foreign_gather.Reset();
    g_dev.pso_foreign_build.Reset();
    g_dev.pso_score_mark.Reset();
    g_dev.pso_score_block.Reset();
    g_dev.pso_score_label.Reset();
    g_dev.pso_score_link.Reset();
    g_dev.pso_score_tally.Reset();
    g_dev.pso_score_settle.Reset();
    g_dev.pso_score_hold.Reset();
    g_dev.pso_bend.Reset();
    for (auto& c : g_dev.bend_cells) c.Reset();
    g_dev.bend_matrix.Reset();
    g_dev.bend_w = g_dev.bend_h = 0;
    g_dev.pso_pieces_count.Reset();
    g_dev.pso_pieces_build.Reset();
    g_dev.foreign_bins.Reset();
    g_dev.pso_mask.Reset();
    g_dev.pso_blit.Reset();
    g_dev.pso_compose.Reset();
    g_dev.pso_near_mask.Reset();
    g_dev.pso_character_mask.Reset();
    g_dev.pso_character_hold.Reset();
    g_dev.pso_carry.Reset();
    g_dev.compose_format = DXGI_FORMAT_UNKNOWN;
    g_dev.blit_format = DXGI_FORMAT_UNKNOWN;
    g_dev.pso_overlay.Reset();
    g_dev.pso_scrub.Reset();
    g_dev.pso_paste.Reset();
    g_dev.paste_format = DXGI_FORMAT_UNKNOWN;
    drop_overlay();
    g_dev.cs_rs.Reset();
    g_dev.gfx_rs.Reset();
    g_dev.heap.Reset();
    g_dev.rtv_heap.Reset();
    g_dev.zeros.Reset();
    g_dev.fence.Reset();
    if (g_dev.fence_event) CloseHandle(g_dev.fence_event);
    g_dev.fence_event = nullptr;
    g_dev.fence_next = 0;
    g_dev.next_slot = 0;
    g_dev.dev.Reset();
    g_dev.native = nullptr;
    g_dev.proxy = false;
}

bool init_device(ID3D12Device* native, char* why, size_t why_size) {
    if (g_dev.ready.load()) return true;
    ComPtr<ID3D12Device> dev;
    {
        std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
        dev = g_ngx_device;
    }
    if (!dev) {
        std::snprintf(why, why_size, "waiting for the game's first DLSS frame (turn DLSS on)");
        return false;
    }
    static int64_t last_failure = 0;
    static char last_why[256] = "";
    if (ms_since(last_failure) < 5000.0) {
        std::snprintf(why, why_size, "%s (retrying)", last_why);
        return false;
    }
    if (const int shaders = compile_shaders(); shaders <= 0) {
        std::snprintf(why, why_size, shaders ? "its shaders could not be compiled (see HSF.log)" : "getting ready");
        if (!shaders) return false;
        std::snprintf(last_why, sizeof(last_why), "%s", why);
        last_failure = qpc_now();
        return false;
    }

    std::unique_lock<std::shared_mutex> dev_lock(g_dev_lock);
    g_dev.native = native;
    g_dev.dev = dev;
    g_dev.proxy = dev.Get() != g_dev.native;
    const auto fail = [&](const char* what, HRESULT hr) {
        std::snprintf(why, why_size, "%s failed (0x%08X)", what, unsigned(hr));
        std::snprintf(last_why, sizeof(last_why), "%s", why);
        logf(Log::error, "%s", why);
        last_failure = qpc_now();
        dev_lock.unlock();
        teardown();
        return false;
    };
    HRESULT hr;

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kHeapSize;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dev.heap)))) return fail("CreateDescriptorHeap", hr);
    g_dev.cpu0 = g_dev.heap->GetCPUDescriptorHandleForHeapStart();
    g_dev.gpu0 = g_dev.heap->GetGPUDescriptorHandleForHeapStart();
    g_dev.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC rd{};
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = kRtvs;
    if (FAILED(hr = dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_dev.rtv_heap)))) return fail("CreateDescriptorHeap (RTV)", hr);
    g_dev.rtv0 = g_dev.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    g_dev.rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    // Every table entry gets a null descriptor first.
    for (UINT i = 0; i < kHeapSize; ++i) {
        bool uav = false;
        if (i < kDepthBase) {
            uav = slot_descriptor_is_uav(i % kSlotDescriptors);
        } else if (i < kOverlayBase) {
            uav = (i - kDepthBase) % kDepthSetSize >= 4;
        } else if (i < kScrubBase) {
            const UINT local = (i - kOverlayBase) % kOverlaySetSize;
            uav = local >= 4 && local < 8;
        } else {
            uav = (i - kScrubBase) % kScrubSetSize >= 4;
        }
        if (uav)
            write_uav(i, nullptr, DXGI_FORMAT_R32_FLOAT);
        else
            write_srv(i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    }

    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.coverage->GetBufferPointer(), g_blobs.coverage->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.cs_rs))))
        return fail("CreateRootSignature (compute)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.blit_vs->GetBufferPointer(), g_blobs.blit_vs->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.gfx_rs))))
        return fail("CreateRootSignature (graphics)", hr);
    const auto compute_pso = [&](ID3DBlob* cs, ComPtr<ID3D12PipelineState>& out) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = g_dev.cs_rs.Get();
        d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        return dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&out));
    };
    if (FAILED(hr = compute_pso(g_blobs.depth_copy.Get(), g_dev.pso_depth_copy))) return fail("CreateComputePipelineState (depth)", hr);
    if (FAILED(hr = compute_pso(g_blobs.depth_convert.Get(), g_dev.pso_depth_convert)))
        return fail("CreateComputePipelineState (depth conversion)", hr);
    if (FAILED(hr = compute_pso(g_blobs.fill.Get(), g_dev.pso_fill))) return fail("CreateComputePipelineState (fill)", hr);
    if (FAILED(hr = compute_pso(g_blobs.coverage.Get(), g_dev.pso_coverage))) return fail("CreateComputePipelineState (coverage)", hr);
    // The HUD in the game's own colours (kForeign): without it only that one kind of HUD is not held still.
    if (FAILED(compute_pso(g_blobs.foreign_clear.Get(), g_dev.pso_foreign_clear)) || FAILED(compute_pso(g_blobs.foreign_gather.Get(), g_dev.pso_foreign_gather)) ||
        FAILED(compute_pso(g_blobs.foreign_build.Get(), g_dev.pso_foreign_build)))
        g_dev.pso_foreign_clear.Reset();
    else
        g_dev.foreign_bins = make_buffer(3 * 256 * 8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         L"HSF Reflex 2 HUD colour tables");
    if (FAILED(compute_pso(g_blobs.score_mark.Get(), g_dev.pso_score_mark)) || FAILED(compute_pso(g_blobs.score_block.Get(), g_dev.pso_score_block)) ||
        FAILED(compute_pso(g_blobs.score_label.Get(), g_dev.pso_score_label)) || FAILED(compute_pso(g_blobs.score_link.Get(), g_dev.pso_score_link)) ||
        FAILED(compute_pso(g_blobs.score_tally.Get(), g_dev.pso_score_tally)) || FAILED(compute_pso(g_blobs.score_settle.Get(), g_dev.pso_score_settle)) ||
        FAILED(compute_pso(g_blobs.score_hold.Get(), g_dev.pso_score_hold)))
        g_dev.pso_score_mark.Reset();
    if (FAILED(compute_pso(g_blobs.bend.Get(), g_dev.pso_bend))) g_dev.pso_bend.Reset();
    if (FAILED(compute_pso(g_blobs.pieces_count.Get(), g_dev.pso_pieces_count)) || FAILED(compute_pso(g_blobs.pieces_build.Get(), g_dev.pso_pieces_build)))
        g_dev.pso_pieces_build.Reset();
    if (FAILED(hr = compute_pso(g_blobs.mask.Get(), g_dev.pso_mask))) return fail("CreateComputePipelineState (mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.near_mask.Get(), g_dev.pso_near_mask))) return fail("CreateComputePipelineState (near mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.character_mask.Get(), g_dev.pso_character_mask)))
        return fail("CreateComputePipelineState (character mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.character_hold.Get(), g_dev.pso_character_hold)))
        return fail("CreateComputePipelineState (character hold)", hr);
    if (FAILED(hr = compute_pso(g_blobs.carry.Get(), g_dev.pso_carry))) return fail("CreateComputePipelineState (carry)", hr);
    // The overlay layer: without it HSF's and ReShade's menus turn with the warp where it runs after them.
    if (FAILED(compute_pso(g_blobs.overlay.Get(), g_dev.pso_overlay))) g_dev.pso_overlay.Reset();
    if (FAILED(compute_pso(g_blobs.scrub.Get(), g_dev.pso_scrub))) g_dev.pso_scrub.Reset();

    for (Slot& s : g_dev.slots) {
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
            return fail("CreateCommandAllocator", hr);
        if (FAILED(hr = make_list(s.allocator.Get(), s.list, s.exec))) return fail("creating a command list", hr);
        s.matrix = make_buffer(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                               L"HSF Reflex 2 matrix buffer");
        s.stats = make_buffer(kStatsAlloc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                              L"HSF Reflex 2 statistics");
        s.readback = make_buffer(kStatsAlloc, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                                 L"HSF Reflex 2 statistics readback");
        if (!s.matrix || !s.stats || !s.readback) return fail("creating buffers", E_OUTOFMEMORY);
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = s.matrix->Map(0, &none, &p)) || !p) return fail("mapping the matrix buffer", hr);
        s.matrix_ptr = static_cast<float*>(p);
        write_matrix(s.matrix_ptr, CamParams{}, 0, 0);
        s.fence_value = 0;
        s.active = false;
    }
    g_dev.zeros = make_buffer(kStatsAlloc, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                              L"HSF Reflex 2 zeros");
    if (!g_dev.zeros) return fail("creating buffers", E_OUTOFMEMORY);
    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = g_dev.zeros->Map(0, &none, &p)) || !p) return fail("mapping a buffer", hr);
        std::memset(p, 0, kStatsAlloc);
        g_dev.zeros->Unmap(0, nullptr);
    }
    // The fence is signalled on the native present queue.
    if (FAILED(hr = g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_dev.fence)))) return fail("CreateFence", hr);
    g_dev.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_dev.fence_next = 0;
    g_dev.next_slot = 0;
    for (int i = 0; i < 2; ++i) {
        g_hud_frame[i] = ~0ull;
        g_hud_source[i] = 0;
    }
    g_hud_latest = -1;
    g_dev.ready = true;
    dev_lock.unlock();
    start_latch();
    logf(Log::info, "device objects created (%s device)", g_dev.proxy ? "ReShade proxy" : "native");
    return true;
}

// A full-screen pass with the blit's vertex shader and root signature, writing `count` render targets.
ComPtr<ID3D12PipelineState> make_gfx_pso(ID3DBlob* ps, const DXGI_FORMAT* formats, UINT count) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g_dev.gfx_rs.Get();
    d.VS = {g_blobs.blit_vs->GetBufferPointer(), g_blobs.blit_vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    D3D12_RENDER_TARGET_BLEND_DESC rt{};
    rt.BlendEnable = FALSE;
    rt.LogicOpEnable = FALSE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_ZERO;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = FALSE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DepthStencilState.StencilEnable = FALSE;
    d.DepthStencilState.StencilReadMask = 0xFF;
    d.DepthStencilState.StencilWriteMask = 0xFF;
    const D3D12_DEPTH_STENCILOP_DESC keep = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                             D3D12_COMPARISON_FUNC_ALWAYS};
    d.DepthStencilState.FrontFace = keep;
    d.DepthStencilState.BackFace = keep;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = count;
    for (UINT i = 0; i < count; ++i) {
        d.BlendState.RenderTarget[i] = rt;
        d.RTVFormats[i] = formats[i];
    }
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = g_dev.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) logf(Log::error, "CreateGraphicsPipelineState (format %d, %u targets) failed: 0x%08X", int(formats[0]), count, unsigned(hr));
    return pso;
}

ComPtr<ID3D12PipelineState> make_blit_pso(DXGI_FORMAT format) { return make_gfx_pso(g_blobs.blit_ps.Get(), &format, 1); }

// Puts together what Latewarp moves of a picture DLSS Frame Generation made (`format`) and its HUD layer.
ComPtr<ID3D12PipelineState> make_compose_pso(DXGI_FORMAT format) {
    const DXGI_FORMAT formats[2] = {format, kWarpFormat};
    return make_gfx_pso(g_blobs.compose_ps.Get(), formats, 2);
}

// The format can be a render target (textures that record_compose writes).
bool can_render(DXGI_FORMAT f) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT s{};
    s.Format = f;
    return g_dev.dev && SUCCEEDED(g_dev.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof(s))) &&
           (s.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
}

bool ensure_blit_pso(DXGI_FORMAT format) {
    if (g_dev.pso_blit && g_dev.blit_format == format) return true;
    wait_idle();
    g_dev.pso_blit = make_blit_pso(format);
    g_dev.blit_format = g_dev.pso_blit ? format : DXGI_FORMAT_UNKNOWN;
    return g_dev.pso_blit != nullptr;
}

// ----------------------------------------------------------------------------------------------------
// Overlay layer (Warp::overlay_before / overlay_after)
// ----------------------------------------------------------------------------------------------------

constexpr double kOverlayMostShare = 0.35;  // a layer bigger than this is no overlay (something else changed the picture after the effects): none pasted
constexpr double kOverlayFreshMs = 100.0;   // a layer older than this belongs to no picture being warped now

// Made and filled on the game's present thread; read by the warp on the thread that presents DLSS-G's pictures. All under `mutex`.
struct Overlay {
    std::mutex mutex;
    ComPtr<ID3D12Resource> clean, shown, layer[2], count[2], readback;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool clean_ok = false;  // this frame's copy after the effects is recorded
    int next = 0, ready = -1;
    int64_t built_qpc = 0;
    const uint32_t* counts = nullptr;  // readback, mapped: each layer's last pixel count (4 values a layer)
    uint64_t builds = 0, pastes = 0, scrubs = 0;
    int64_t log_at = 0;
    // Its own command lists, run on the game's queue after ReShade's: recording into ReShade's immediate list changed its descriptor heaps, and ReShade then
    // drew its overlay (HSF's menu and overlay with it) with HSF's heap, so nothing showed (2026-12-20, Village).
    static constexpr int kAllocs = 12;  // up to three lists a frame (the depth too, Warp::bring_depth), four frames deep
    ComPtr<ID3D12CommandAllocator> alloc[kAllocs];
    ComPtr<ID3D12GraphicsCommandList> list;
    ID3D12CommandList* exec = nullptr;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t value = 0, alloc_value[kAllocs] = {};
    int next_alloc = 0;
} g_ov;

bool make_overlay_lists() {
    if (g_ov.list) return true;
    for (auto& a : g_ov.alloc)
        if (FAILED(g_dev.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(make_list(g_ov.alloc[0].Get(), g_ov.list, g_ov.exec))) return false;
    if (FAILED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ov.fence)))) {
        g_ov.list.Reset();
        return false;
    }
    g_ov.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_ov.value = 0;
    for (auto& v : g_ov.alloc_value) v = 0;
    return true;
}

ID3D12GraphicsCommandList* begin_overlay_list() {
    if (!make_overlay_lists()) return nullptr;
    const int k = g_ov.next_alloc;
    wait_fence(g_ov.fence.Get(), g_ov.event, g_ov.alloc_value[k], 2000);
    if (g_ov.fence->GetCompletedValue() < g_ov.alloc_value[k]) return nullptr;  // the GPU is far behind: skip this frame
    g_ov.alloc[k]->Reset();
    g_ov.list->Reset(g_ov.alloc[k].Get(), nullptr);
    return g_ov.list.Get();
}

void submit_overlay_list(ID3D12CommandQueue* queue) {
    const int k = g_ov.next_alloc;
    g_ov.list->Close();
    queue->ExecuteCommandLists(1, &g_ov.exec);
    queue->Signal(g_ov.fence.Get(), ++g_ov.value);
    g_ov.alloc_value[k] = g_ov.value;
    g_ov.next_alloc = (k + 1) % Overlay::kAllocs;
}

void drop_overlay_locked() {
    wait_fence(g_ov.fence.Get(), g_ov.event, g_ov.value, 2000);
    if (g_ov.readback && g_ov.counts) g_ov.readback->Unmap(0, nullptr);
    g_ov.counts = nullptr;
    bury(std::move(g_ov.clean));
    bury(std::move(g_ov.shown));
    for (int i = 0; i < 2; ++i) {
        bury(std::move(g_ov.layer[i]));
        bury(std::move(g_ov.count[i]));
    }
    bury(std::move(g_ov.readback));
    g_ov.w = g_ov.h = 0;
    g_ov.format = DXGI_FORMAT_UNKNOWN;
    g_ov.clean_ok = false;
    g_ov.ready = -1;
}

void drop_overlay() {
    std::lock_guard<std::mutex> lock(g_ov.mutex);
    drop_overlay_locked();
    g_ov.list.Reset();
    g_ov.exec = nullptr;
    for (auto& a : g_ov.alloc) a.Reset();
    g_ov.fence.Reset();
    if (g_ov.event) CloseHandle(g_ov.event);
    g_ov.event = nullptr;
    g_ov.next_alloc = 0;
}

bool ensure_overlay_locked(uint32_t w, uint32_t h, DXGI_FORMAT format) {
    if (g_ov.clean && g_ov.w == w && g_ov.h == h && g_ov.format == format) return true;
    drop_overlay_locked();
    const DXGI_FORMAT typed = typed_format(format);
    g_ov.clean = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 picture after the effects");
    g_ov.shown = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 picture with the overlays");
    for (int i = 0; i < 2; ++i) {
        g_ov.layer[i] = make_texture(w, h, kWarpFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kAllSrv, L"HSF Reflex 2 overlay layer");
        g_ov.count[i] = make_buffer(16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kAllSrv, L"HSF Reflex 2 overlay size");
    }
    g_ov.readback = make_buffer(32, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"HSF Reflex 2 overlay size readback");
    if (!g_ov.clean || !g_ov.shown || !g_ov.layer[0] || !g_ov.layer[1] || !g_ov.count[0] || !g_ov.count[1] || !g_ov.readback) {
        drop_overlay_locked();
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE all{0, 32};
    if (SUCCEEDED(g_ov.readback->Map(0, &all, &mapped))) g_ov.counts = static_cast<const uint32_t*>(mapped);
    for (int i = 0; i < 2; ++i) {
        const UINT base = kOverlayBase + UINT(i) * kOverlaySetSize;
        write_srv(base + 0, g_ov.clean.Get(), typed);
        write_srv(base + 1, g_ov.shown.Get(), typed);
        write_uav(base + 4, g_ov.layer[i].Get(), kWarpFormat);
        write_uav_raw(base + 5, g_ov.count[i].Get(), 16);
        write_srv(base + 8, g_ov.layer[i].Get(), kWarpFormat);
        D3D12_SHADER_RESOURCE_VIEW_DESC c{};
        c.Format = DXGI_FORMAT_R32_UINT;
        c.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        c.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        c.Buffer.NumElements = 4;
        g_dev.dev->CreateShaderResourceView(g_ov.count[i].Get(), &c, cpu_at(base + 11));
    }
    g_ov.w = w;
    g_ov.h = h;
    g_ov.format = format;
    logf(Log::info, "overlay layer textures created: %ux%u, format %d (HSF's and ReShade's menus stay out of the warp)", w, h, int(format));
    return true;
}

bool ensure_paste_pso(DXGI_FORMAT format) {
    if (!g_blobs.paste_ps) return false;
    if (g_dev.pso_paste && g_dev.paste_format == format) return true;
    if (g_dev.pso_paste) wait_idle();
    g_dev.pso_paste = make_gfx_pso(g_blobs.paste_ps.Get(), &format, 1);
    g_dev.paste_format = g_dev.pso_paste ? format : DXGI_FORMAT_UNKNOWN;
    return g_dev.pso_paste != nullptr;
}

// After the warped picture is drawn into the back buffer (render target, viewport and the blit's root signature set): the newest overlay layer on top.
void paste_overlay(ID3D12GraphicsCommandList* L, Slot& s, uint32_t w, uint32_t h, DXGI_FORMAT format) {
    if (!g_dev.pso_paste || g_dev.paste_format != format) return;
    std::lock_guard<std::mutex> lock(g_ov.mutex);
    if (g_ov.ready < 0 || g_ov.w != w || g_ov.h != h || ms_since(g_ov.built_qpc) > kOverlayFreshMs) return;
    const int j = g_ov.ready;
    s.held[7] = g_ov.layer[j];
    s.held[8] = g_ov.count[j];
    struct {
        uint32_t view, convert;
        float w, h, strength;
        uint32_t max_pixels, slot, flags;
    } c{0, 0, float(w), float(h), 0.0f, uint32_t(double(w) * double(h) * kOverlayMostShare), 0, 0};
    L->SetPipelineState(g_dev.pso_paste.Get());
    L->SetGraphicsRoot32BitConstants(0, 8, &c, 0);
    L->SetGraphicsRootDescriptorTable(2, gpu_at(kOverlayBase + UINT(j) * kOverlaySetSize + 8));
    L->DrawInstanced(3, 1, 0, 0);
    ++g_ov.pastes;
}

// Before the warp: the picture it moves without the overlays ReShade drew into the real frame (kScrub). Returns the picture to warp: `picture` itself when
// there is no fresh layer or no overlay showed lately. `state`: the picture's state, also its state afterwards.
ID3D12Resource* scrub_overlay(ID3D12GraphicsCommandList* L, Slot& s, UINT slot_index, ID3D12Resource* picture, D3D12_RESOURCE_STATES state, uint32_t w, uint32_t h,
                              bool finished_frame = false) {
    Frame& f = g_frame;
    ID3D12Resource* const out = finished_frame ? f.frame_scrub.Get() : f.scrub.Get();
    if (!g_dev.pso_scrub || !out || !picture) return picture;
    std::lock_guard<std::mutex> lock(g_ov.mutex);
    if (g_ov.ready < 0 || g_ov.w != w || g_ov.h != h || ms_since(g_ov.built_qpc) > kOverlayFreshMs || !g_ov.counts) return picture;
    // Both layers' last counts (the newest may still be on the GPU): no overlay in either, nothing to take out.
    const uint32_t most = uint32_t(double(w) * double(h) * kOverlayMostShare);
    const uint32_t a = g_ov.counts[0], b = g_ov.counts[4];
    if ((a == 0 && b == 0) || a > most || b > most) return picture;
    const int j = g_ov.ready;
    s.held[7] = g_ov.layer[j];
    s.held[9] = g_ov.clean;
    const UINT base = kScrubBase + (slot_index * 2 + (finished_frame ? 1 : 0)) * kScrubSetSize;
    write_srv(base + 0, g_ov.clean.Get(), typed_format(g_ov.format));
    write_srv(base + 1, g_ov.layer[j].Get(), kWarpFormat);
    const D3D12_RESOURCE_DESC pd = picture->GetDesc();
    write_srv(base + 2, picture, typed_format(pd.Format));
    write_uav(base + 4, out, kWarpFormat);
    if (state != kNpsr && state != kAllSrv) barrier(L, picture, state, kNpsr);
    barrier(L, out, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    const int32_t c[4] = {int32_t(w), int32_t(h), 2, 0};
    L->SetComputeRoot32BitConstants(0, 4, c, 0);
    L->SetComputeRootDescriptorTable(1, gpu_at(base));
    L->SetComputeRootDescriptorTable(2, gpu_at(base + 4));
    L->SetPipelineState(g_dev.pso_scrub.Get());
    L->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    barrier(L, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
    if (state != kNpsr && state != kAllSrv) barrier(L, picture, kNpsr, state);
    if (!finished_frame) ++g_ov.scrubs;
    return out;
}

// Textures that depend on the back buffer size and format (present thread).
bool ensure_frame(uint32_t w, uint32_t h, DXGI_FORMAT format) {
    Frame& f = g_frame;
    if (f.bb_copy && f.w == w && f.h == h && f.format == format) return true;
    wait_idle();
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    bury(std::move(f.hud[0]));  // game command lists may still copy into these
    bury(std::move(f.hud[1]));
    f = Frame{};
    for (Slot& s : g_dev.slots) s.probe_qpc = 0;
    g_hud_latest = -1;
    const DXGI_FORMAT typed = typed_format(format);
    f.bb_copy = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 frame copy");
    f.hud[0] = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 HUD-less 0");
    f.hud[1] = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 HUD-less 1");
    if (!f.bb_copy || !f.hud[0] || !f.hud[1]) {
        f = Frame{};
        return false;
    }
    f.w = w;
    f.h = h;
    f.format = format;
    logf(Log::info, "frame textures created: %ux%u, back buffer format %d", w, h, int(format));
    return true;
}

// Allocated only when frame generation is used. A failed allocation falls back to whole-picture warp.
bool ensure_fg_snapshots() {
    Frame& f = g_frame;
    if (!f.fg_color) f.fg_color = make_texture(f.w, f.h, typed_format(f.format), D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 FG scene");
    if (!f.last_ui) f.last_ui = make_texture(f.w, f.h, kFgLayerFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kAllSrv, L"HSF Reflex 2 FG HUD mask");
    if (!f.mask_count) f.mask_count = make_buffer(kStatsAlloc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                                                 D3D12_RESOURCE_STATE_COMMON, L"HSF Reflex 2 FG mask size");
    return f.fg_color && f.last_ui && f.mask_count;
}

// The textures of the warp in the game's frames.
bool ensure_inband_textures() {
    Frame& f = g_frame;
    if (f.ui && f.out && f.mask && f.depth && f.gen && f.scrub && f.frame_scrub) return true;
    const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    f.ui = make_texture(f.w, f.h, kWarpFormat, uav | rt, kAllSrv, L"HSF Reflex 2 UI layer");
    const DXGI_FORMAT typed = typed_format(f.format);
    f.gen = make_texture(f.w, f.h, typed, can_render(typed) ? rt : D3D12_RESOURCE_FLAG_NONE, kNpsr,
                         L"HSF Reflex 2 generated picture without the HUD");
    f.out = make_texture(f.w, f.h, kWarpFormat, uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"HSF Reflex 2 output");
    f.mask = make_texture(f.w, f.h, kMaskFormat, uav, kAllSrv, L"HSF Reflex 2 weapon mask");
    f.depth = make_texture(f.w, f.h, kWarpDepthFormat, uav, kNpsr, L"HSF Reflex 2 depth");
    f.scrub = make_texture(f.w, f.h, kWarpFormat, uav, kNpsr, L"HSF Reflex 2 picture without the overlays");
    f.frame_scrub = make_texture(f.w, f.h, kWarpFormat, uav, kNpsr, L"HSF Reflex 2 finished frame without the overlays");
    return f.ui && f.out && f.mask && f.depth && f.gen && f.scrub && f.frame_scrub;
}

// Records a copy of subresource 0 of `src` (in `state`) into `dst`, restoring both states.
void record_copy(ID3D12GraphicsCommandList* list, ID3D12Resource* src, D3D12_RESOURCE_STATES state, ID3D12Resource* dst,
                 const D3D12_BOX* box = nullptr, D3D12_RESOURCE_STATES dst_state = kNpsr) {
    const bool readable = (state & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
    D3D12_RESOURCE_BARRIER b[2];
    UINT n = 0;
    if (!readable) b[n++] = transition(src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[n++] = transition(dst, dst_state, D3D12_RESOURCE_STATE_COPY_DEST);
    // A depth/stencil source can have a different state on its stencil plane.
    for (UINT i = 0; i < n; ++i) b[i].Transition.Subresource = 0;
    list->ResourceBarrier(n, b);
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = dst;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, box);
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    list->ResourceBarrier(n, b);
}

// How a HUD-less texture maps onto the frame: all of it when it has the frame's size, else the area the game
// tagged when that has the frame's size (games may keep a texture larger than the screen, the picture in a part
// of it). The same format family and one sample. Its first subresource is copied. g_hud_mutex held.
struct HudCopy {
    bool ok = false;
    bool use_box = false;
    D3D12_BOX box{};
};
HudCopy hud_copy(ID3D12Resource* src, const uint32_t* extent) {
    HudCopy c;
    const D3D12_RESOURCE_DESC d = src->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || format_family(d.Format) != format_family(g_frame.format))
        return c;
    if (d.Width == g_frame.w && d.Height == g_frame.h) {
        c.ok = true;
        return c;
    }
    if (extent && extent[2] == g_frame.w && extent[3] == g_frame.h && uint64_t(extent[1]) + extent[2] <= d.Width &&
        uint64_t(extent[0]) + extent[3] <= d.Height) {
        c.ok = c.use_box = true;
        c.box = D3D12_BOX{extent[1], extent[0], 0, extent[1] + extent[2], extent[0] + extent[3], 1};
    }
    return c;
}

void note_device_for_ngx(ID3D12Device* device) {
    if (!device) return;
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    if (g_ngx_device.Get() == device) return;
    if (g_ngx_device) g_reset_requested = true;
    g_ngx_device = device;
}

void note_ngx_list(ID3D12GraphicsCommandList* list) {
    if (!list) return;
    ComPtr<ID3D12Device> d;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || !d) return;
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    if (g_ngx_device.Get() == d.Get()) return;
    if (g_ngx_device) g_reset_requested = true;  // the game made a new device
    g_ngx_device = d;
}

// ----------------------------------------------------------------------------------------------------
// Per-frame decisions
// ----------------------------------------------------------------------------------------------------

bool is_foreground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

bool cursor_visible() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor != nullptr;
}

// The mouse moves but the game's camera does not turn with it (a menu that draws the game's own cursor).
bool camera_ignores_mouse() { return g_settings.skip_when_camera_still && camera::follows_mouse() == 0; }

const char* skip_reason(bool foreground) {
    if (g_settings.test_yaw != 0.0f) return nullptr;  // a test: warped whatever is on screen
    if (!foreground) return "paused: the game is not the foreground window";
    if (g_settings.skip_when_cursor && cursor_visible()) return "paused: mouse cursor visible (menu or ReShade overlay)";
    if (camera_ignores_mouse()) return "paused: no player input turns the camera (menu or cutscene)";
    if (flowcam::Learning()) return "paused: HSF is measuring how the mouse turns the camera (turn the camera in game for a moment; once per game)";
    return nullptr;
}

void publish(WarpStatus& st, uint64_t frame) {
    st.presents = frame;
    st.frames_warped = g_frames_warped;
    st.proxy_device = g_dev.proxy;
    std::snprintf(st.latewarp, sizeof(st.latewarp), "%s", g_lw.status);
    st.latewarp_error = g_lw.last_error;
    st.hud_coverage = g_last_coverage;
    st.hud_trusted = g_fg.on ? g_last_coverage <= g_settings.hud_max_coverage : frame >= g_hud_untrusted_until;
    st.big_ui = frame < g_big_ui_until;
    st.fg_on = g_fg.on;
    st.fg_steady = g_fg.cadence.size >= 2 && g_fg.cadence.place < g_fg.cadence.size;
    st.fg_size = g_fg.cadence.size;
    st.game_fps = g_game_fps;
    st.picture_fps = g_picture_fps;
    st.turn_source = g_turn_source.load();
    std::lock_guard<std::mutex> lock(g_status_mutex);
    g_status = st;
}

// ----------------------------------------------------------------------------------------------------
// Game-side recording (present thread): the finished frame, its HUD-less picture, HUD layer and mask
// ----------------------------------------------------------------------------------------------------

struct Prep {
    uint64_t frame = 0;
    ID3D12Resource* bb = nullptr;
    uint32_t w = 0, h = 0;
    Slot* slot = nullptr;
    int slot_index = -1;
    UINT base = 0;
    ID3D12GraphicsCommandList* L = nullptr;
    ID3D12Resource* hudless = nullptr;
    HudSource hud_source = HudSource::none;
    ComPtr<ID3D12Resource> sl_res;  // the Streamline HUD-less tag, copied at present
    TagEntry hud_pic;               // the picture right after the HUD draw of the same game frame (capture_with_hud), if any
    bool pair = false;              // the HUD mask compares hud_pic with the HUD-less picture, not the finished frame
    TagEntry foreign_before, foreign_after;  // the picture in the game's colours before and with its HUD (Warp::capture_foreign)
    bool foreign = false;                    // the HUD-less picture is rebuilt from them (kForeign)
    uint64_t score_key = 0;  // the group of draws the pair was copied before (hud_start.h)
    bool hud_known = false;  // the HUD-less picture differs only where the HUD was found by what stays on the screen (kHudSteady)
    bool pieces = false;                     // they are the back buffer before and with the HUD pieces ahead of a screen effect (kPieces)
    int64_t scene_tag = 0;
    D3D12_RESOURCE_STATES sl_state = D3D12_RESOURCE_STATE_COMMON;
    bool sl_has_index = false, sl_stale = false;
    uint32_t sl_index = 0;
    HudCopy sl_copy;                // which part of it
    bool hud_measured = false, hud_used = false, masked = false;
    bool character_mask = false, character_motion = false;
    bool depth_pivot = false;
    TagEntry sl_ui;
    DXGI_FORMAT ui_format = DXGI_FORMAT_UNKNOWN;
    bool alpha_only = false;
    ComPtr<ID3D12Resource> depth_tex;  // DLSS depth copy (the game's depth values, top-left depth_w x depth_h)
    uint32_t depth_w = 0, depth_h = 0;
    bool depth_inverted = true;
    TagEntry sl_depth;                 // the Streamline depth tag of this frame
    bool fg_depth_cached = false;      // frame generation: the warp's depth comes from the snapshot (g_frame.fg_depth)
    bool by_index = false;             // the presented frame's Streamline index is known (Reflex marker)
    uint32_t present_index = 0;
    int hud_match = 0, depth_match = 0, cam_match = 0;  // 2: the presented frame's own, 1: the newest, 0: none
    camera::FrameCam cam;              // the game's camera of this frame (cam_match > 0)
    bool grouped_camera = false;       // same direct DLSS evaluation as the first picture of this FG group
    float orbit = 0.0f, near_o = 0.1f, far_o = 1000.0f;
    DepthSource depth_source = DepthSource::none;
    bool own_copy = false;   // depth_tex is the presented frame's, not just the newest
    bool generated = false;  // a picture DLSS Frame Generation made (see FgState)
    float fg_t = 1.0f;       // where it lies from the frame before (0) to its own (1)
};

bool current_direct_camera(const Prep& p) {
    return p.cam.ngx && p.cam.qpc && (p.cam.present == p.frame || p.grouped_camera);
}

// Camera check (after MFGAdaUnlock-RenoDx's Frame Warp, MIT): the turn HSF reads from two consecutive cameras (Streamline constants) must move a
// far point at the screen centre where the game's own clipToPrevClip moves it. A game whose constants HSF reads wrong fails this.
// Reflex2CameraCheck: 1 logs the result every 10 s, 2 also pauses Frame Warp while most recent checks disagree.
struct CameraCheck {
    uint32_t last_index = 0;
    bool have_last = false;
    uint32_t bad_bits = 0;  // the last 32 checks of a turn, a bit set for each disagreement
    uint64_t checks = 0, turns = 0, agree = 0, flipped = 0;
    double game_px = 0.0, ours_px = 0.0, miss_px = 0.0;
    int64_t last_log = 0;
} g_cam_check;

bool camera_check_failing() {
    return g_settings.camera_check == 2 && std::popcount(g_cam_check.bad_bits) >= 16;
}

void check_camera(const Prep& p, uint32_t w, uint32_t h) {
    if (!g_settings.camera_check || !p.by_index || p.cam_match != 2 || p.cam.ngx) return;
    const camera::FrameCam& cur = p.cam;
    if (!cur.motion_ok || !cur.orientation_ok || !(cur.vfov > 0.05f && cur.vfov < 3.0f) || !(cur.aspect > 0.1f)) return;
    if (g_cam_check.have_last && g_cam_check.last_index == p.present_index) return;
    g_cam_check.last_index = p.present_index;
    g_cam_check.have_last = true;
    camera::FrameCam prev;
    if (camera::find(true, p.present_index - 1, prev) != 2 || !prev.orientation_ok) return;
    const camera::Shift sh = camera::step_between(camera::pose_of(prev), camera::pose_of(cur));
    if (!sh.ok) return;
    // The game's: a far point at the centre of this frame, in the previous frame's clip space (row vector times matrix, as in kCharacterMask).
    // The far end of the depth range: with the game's projection known, whichever end is farther (reversed or standard Z).
    float d = cur.inverted == 1 ? 1e-4f : 0.9999f;
    if (cur.depth_ok && cur.inverted == -1) {
        const float w_lo = std::fabs(cur.lin_b / (1e-4f - cur.lin_a)), w_hi = std::fabs(cur.lin_b / (0.9999f - cur.lin_a));
        d = (std::isfinite(w_lo) && (!std::isfinite(w_hi) || w_lo > w_hi)) ? 1e-4f : 0.9999f;
    }
    const float v[4] = {0.0f, 0.0f, d, 1.0f};
    float q[4] = {};
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) q[j] += v[i] * cur.clip_to_prev[i * 4 + j];
    if (!(std::fabs(q[3]) > 1e-6f) || !std::isfinite(q[0] + q[1] + q[3])) return;
    const float gx = q[0] / q[3], gy = q[1] / q[3];
    // Ours: turned right by yaw and up by pitch from the previous camera, the point lies right of and above its centre.
    const float tv = std::tan(0.5f * cur.vfov), th = tv * cur.aspect;
    const float ox = std::tan(sh.yaw) / th, oy = std::tan(sh.pitch) / tv;
    const float game_px = std::hypot(gx * 0.5f * float(w), gy * 0.5f * float(h));
    const float ours_px = std::hypot(ox * 0.5f * float(w), oy * 0.5f * float(h));
    const float miss_px = std::hypot((gx - ox) * 0.5f * float(w), (gy - oy) * 0.5f * float(h));
    ++g_cam_check.checks;
    if (std::max(game_px, ours_px) >= 4.0f) {  // a turn: still cameras agree trivially
        const bool ok = miss_px <= std::max(3.0f, 0.2f * std::max(game_px, ours_px));
        const bool flipped = (gx * ox + gy * oy) < 0.0f;
        ++g_cam_check.turns;
        g_cam_check.agree += ok;
        g_cam_check.flipped += flipped;
        g_cam_check.game_px += game_px;
        g_cam_check.ours_px += ours_px;
        g_cam_check.miss_px += miss_px;
        g_cam_check.bad_bits = (g_cam_check.bad_bits << 1) | (ok ? 0u : 1u);
    }
    if (ms_since(g_cam_check.last_log) > 10000.0 && g_cam_check.turns) {
        const double n = double(g_cam_check.turns);
        logf(Log::info, "camera check: %llu of %llu turning frames agree with the game's clipToPrevClip (%llu turn the other way); on average the "
             "game's %.1f px, HSF's %.1f px, apart %.1f px%s", (unsigned long long)g_cam_check.agree, (unsigned long long)g_cam_check.turns,
             (unsigned long long)g_cam_check.flipped, g_cam_check.game_px / n, g_cam_check.ours_px / n, g_cam_check.miss_px / n,
             g_settings.camera_check == 2 ? (camera_check_failing() ? " - Frame Warp paused" : " (pauses Frame Warp when most disagree)") : " (log only)");
        g_cam_check.last_log = qpc_now();
        g_cam_check.turns = g_cam_check.agree = g_cam_check.flipped = g_cam_check.checks = 0;
        g_cam_check.game_px = g_cam_check.ours_px = g_cam_check.miss_px = 0.0;
    }
}

void pick_camera(Prep& p) {
    p.cam_match = camera::find(p.by_index, p.present_index, p.cam, p.frame);
    check_camera(p, p.w, p.h);
    if (!g_fg.on || !p.by_index || p.cam_match == 2) return;
    if (g_fg.direct_camera.valid && p.present_index == g_fg.index && p.frame >= g_fg.direct_camera.present &&
        p.frame - g_fg.direct_camera.present < 8 && ms_since(g_fg.direct_camera.qpc) < 100.0) {
        p.cam = g_fg.direct_camera;
        p.cam_match = 1;
        p.grouped_camera = true;
    } else if (current_direct_camera(p) && g_fg.cadence.place == 0) {
        g_fg.direct_camera = p.cam;
    }
}

// Called under g_depth_mutex. A newer evaluation can already be recorded before a
// present. Direct hosts have no Streamline token, so use the shared evaluation stamp.
int depth_copy_for(const Prep& p) {
    if (!p.cam.ngx) {
        if (p.by_index)  // the game may already have drawn a frame or two more
            for (int i = 0; i < kDepthEntries; ++i)
                if (g_depth[i].tex && g_depth[i].game_frame == p.present_index && g_depth[i].frame != ~0ull && g_depth[i].frame + 32 >= p.frame) return i;
        return g_depth_latest;
    }
    if (!current_direct_camera(p)) return -1;
    for (int i = 0; i < kDepthEntries; ++i)
        if (g_depth[i].camera_qpc == p.cam.qpc && g_depth[i].frame == p.cam.present) return i;
    return -1;
}

// 2: the tag of the presented frame (by frame index), 1: the newest recent one, 0: none. With `stale_ok`, else
// the newest one however old (out.stale): games may tag a texture once and keep drawing into it.
// (Without frame generation; see pick_fg_tag.)
int pick_tag(const TagRing& ring, uint64_t frame, bool by_index, uint32_t index, TagEntry& out, bool stale_ok = false) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int newest = -1, any = -1;
    for (int k = 0; k < kTagRing; ++k) {
        const int i = (ring.next + kTagRing - 1 - k) % kTagRing;  // newest first
        const TagEntry& e = ring.e[i];
        if (!e.res) continue;
        if (any < 0) any = i;
        if (e.present + 2 < frame) continue;
        if (by_index && e.has_index && e.index == index) {
            out = e;
            out.stale = false;
            return 2;
        }
        if (newest < 0) newest = i;
    }
    if (newest < 0 && stale_ok) newest = any;
    if (newest < 0) return 0;
    out = ring.e[newest];
    out.stale = newest == any && ring.e[newest].present + 2 < frame;
    return 1;
}

// With frame generation only the tag of the group's own game frame (by its index) is read, at the group's first
// picture: later the game may draw the next frame into the same texture. The game may also tag a frame a little after
// its Reflex present marker, so the next pictures (up to kFgLatePlaces) may still take it while no newer frame is
// tagged. A private snapshot has no such restriction. Expire old tokens even if the index repeats.
enum class FgTag { found, late, too_late, not_yet, newer_only, none };
FgTag pick_fg_tag(TagRing& ring, uint32_t index, uint32_t place, TagEntry& out, int64_t scene_tag = 0) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int match = -1;
    bool newer = false, older = false;
    const double lifetime = &ring == &g_tags_hudless || &ring == &g_tags_hud_pic ? kDifferenceLifetimeMs : 1000.0;
    for (int k = 0; k < kTagRing + kSlots; ++k) {
        const TagEntry& e = ring.e[k];
        if (!e.res || !e.has_index || (scene_tag && e.scene_tag != scene_tag)) continue;
        if (ms_since(e.qpc) > lifetime) continue;
        const int32_t d = int32_t(e.index - index);
        if (d == 0) {
            if (match < 0 || e.qpc > ring.e[match].qpc) match = k;  // (tagged again: the newest)
        } else if (d > 0) {
            newer = true;
        } else {
            older = true;
        }
    }
    if (match >= 0) {
        auto& e = ring.e[match];
        if (!e.snapshot && place != 0 && (place > kFgLatePlaces || newer)) return FgTag::too_late;
        if (e.snapshot) e.read_until = g_dev.fence_next + 1;
        out = e;
        out.stale = false;
        return place == 0 ? FgTag::found : FgTag::late;
    }
    return newer ? FgTag::newer_only : older ? FgTag::not_yet : FgTag::none;
}

void count_fg_tag(FgTag got, uint32_t place) {
    if (got == FgTag::late) ++g_fg.tag_late;
    if (place != 0) return;
    if (got == FgTag::found) ++g_fg.tag_first;
    else if (got == FgTag::not_yet) ++g_fg.tag_not_yet;
    else if (got == FgTag::newer_only) ++g_fg.tag_newer;
}

// Use the tagged alpha channel as coverage only. The finished picture supplies
// the UI colour in the swap chain's encoding, including any post-processing.
bool pick_ui(Prep& p, TagRing& ring, bool alpha_only) {
    TagEntry tag;
    const FgTag got = pick_fg_tag(ring, p.present_index, g_fg.cadence.place, tag);
    if (got != FgTag::found && got != FgTag::late) return false;
    const D3D12_RESOURCE_DESC d = tag.res->GetDesc();
    if (d.Width != p.w || d.Height != p.h || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || !(tag.state & kNpsr) ||
        tag.extent[0] || tag.extent[1] || (tag.extent[2] && tag.extent[2] != p.w) || (tag.extent[3] && tag.extent[3] != p.h))
        return false;
    DXGI_FORMAT fmt = d.Format;
    if (alpha_only) {
        if (fmt == DXGI_FORMAT_R8_TYPELESS) fmt = DXGI_FORMAT_R8_UNORM;
        if (fmt != DXGI_FORMAT_R8_UNORM && fmt != DXGI_FORMAT_R16_UNORM &&
            fmt != DXGI_FORMAT_R16_FLOAT && fmt != DXGI_FORMAT_R32_FLOAT) return false;
    } else {
        if (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
            fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS || fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) fmt = typed_format(fmt);
        if (fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && fmt != DXGI_FORMAT_B8G8R8A8_UNORM &&
            fmt != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB && fmt != DXGI_FORMAT_R10G10B10A2_UNORM && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT)
            return false;
    }
    p.sl_ui = tag;
    p.ui_format = fmt;
    p.alpha_only = alpha_only;
    return true;
}

// ReShade.log: which HUD-less picture keeps the HUD in place, or why none does (a few times, not every frame).
// verdict: 0 kept in place, 1 a large UI on screen (Frame Warp pauses), 2 not used (the HUD is warped).
void log_hud_measurement(HudSource source, float coverage, int verdict, uint64_t frame) {
    static HudSource last_source = HudSource::none;
    static int last_verdict = 0;
    static int64_t last_log = 0;
    static int logs = 0;
    if (source == last_source && verdict == last_verdict) return;
    if (logs >= 40 || (logs >= 6 && ms_since(last_log) < 10000.0)) return;
    last_source = source;
    last_verdict = verdict;
    last_log = qpc_now();
    ++logs;
    if (verdict == 0)
        logf(Log::info, "HUD: kept in place with the HUD-less picture from %s (%.1f%% of the screen counted as HUD, frame %llu)",
             hud_source_name(source), coverage * 100.0f, static_cast<unsigned long long>(frame));
    else if (verdict == 1)
        logf(Log::info,
             "HUD: %.1f%% of the screen differs from the HUD-less picture from %s (limit %.0f%%), which has kept the HUD in place "
             "before: a menu or another large UI, Frame Warp pauses (frame %llu)",
             coverage * 100.0f, hud_source_name(source), g_settings.hud_max_coverage * 100.0f, static_cast<unsigned long long>(frame));
    else
        logf(Log::info,
             "HUD: the HUD-less picture from %s differs from the finished frame in %.1f%% of the screen (limit %.0f%%): not used, the HUD "
             "is warped with the picture (frame %llu)",
             hud_source_name(source), coverage * 100.0f, g_settings.hud_max_coverage * 100.0f, static_cast<unsigned long long>(frame));
}

void store_tag(TagRing& ring, const SlTag& t) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    TagEntry& e = ring.e[ring.next];
    ring.next = (ring.next + 1) % kTagRing;
    e = {};
    e.res = t.resource;
    e.state = D3D12_RESOURCE_STATES(t.state);
    std::memcpy(e.extent, t.extent, sizeof(e.extent));
    e.has_index = t.has_index;
    e.index = t.index;
    e.present = g_presents.load();
    e.qpc = qpc_now();
}

bool saving_fg_tags() {
    return g_settings.fg_support && ms_since(hooks::g_info.fg_qpc.load()) < 1000.0;
}

// A volatile tag can be overwritten as soon as the tagging call returns.
// Copy only plane zero while it is valid. No dispatch or descriptor changes
// on the game's list. The group's first present converts this into its own snapshot.
bool snapshot_fg_tag(TagRing& ring, const SlTag& t, int64_t scene_tag = 0, HudSource source = HudSource::streamline,
                     const CopyOrigin& origin = {}) {
    // Both colour snapshots may already be copy sources without being compute shader inputs.
    const bool color = t.type == 2;
    if (!t.has_index || !t.list || !saving_fg_tags() ||
        t.state == ~0u || (!color && !(t.state & kNpsr)) || t.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::shared_lock<std::shared_mutex> device(g_dev_lock, std::try_to_lock);
    if (!device.owns_lock() || !g_dev.ready.load()) return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(t.list->GetDevice(IID_PPV_ARGS(&dev))) || (dev.Get() != g_dev.dev.Get() && dev.Get() != g_dev.native)) return false;
    const auto d = t.resource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        d.MipLevels != 1 || uint64_t(t.extent[1]) + t.extent[2] > d.Width || uint64_t(t.extent[0]) + t.extent[3] > d.Height)
        return false;
    auto format = d.Format;
    uint32_t width = uint32_t(d.Width), height = d.Height;
    HudCopy copy;
    if (color) {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        if (!g_frame.bb_copy) return false;
        copy = hud_copy(t.resource, t.extent);
        if (!copy.ok) return false;
        width = g_frame.w;
        height = g_frame.h;
        format = typed_format(g_frame.format);
    } else if (t.type == 0) {
        if (depth_srv_format(format) == DXGI_FORMAT_UNKNOWN) return false;
        if (format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) format = DXGI_FORMAT_R32G8X24_TYPELESS;
        if (format == DXGI_FORMAT_D24_UNORM_S8_UINT) format = DXGI_FORMAT_R24G8_TYPELESS;
        if (format == DXGI_FORMAT_D32_FLOAT) format = DXGI_FORMAT_R32_TYPELESS;
        if (format == DXGI_FORMAT_D16_UNORM) format = DXGI_FORMAT_R16_TYPELESS;
    } else if ((format != DXGI_FORMAT_R16G16_FLOAT && format != DXGI_FORMAT_R32G32_FLOAT) ||
               t.extent[0] || t.extent[1]) return false;

    std::lock_guard<std::mutex> lock(g_tags_mutex);
    const uint64_t done = g_dev.fence->GetCompletedValue();
    TagEntry *slot = nullptr, *empty = nullptr;
    for (int k = kTagRing; k < kTagRing + kSlots; ++k) {
        auto& e = ring.e[k];
        if (!e.res) {
            if (!empty) empty = &e;
            continue;
        }
        // Repeated tags for a token share a slot, even when several are issued
        // before Present. Once selected, the group's source stays immutable.
        if (e.has_index && e.index == t.index && ms_since(e.qpc) < kDifferenceLifetimeMs) {
            if (e.scene_tag == scene_tag) {
                if (e.read_until) return true;
                slot = &e;
                break;
            }
            // A re-tagged scene supersedes its earlier unconsumed draw. A late
            // callback for the old tag must not displace the newer pair.
            if (scene_tag && e.scene_tag < scene_tag && !e.read_until) {
                slot = &e;
                break;
            }
        }
        if (e.read_until > done) continue;
        // After the capture, later presents use the group's own scene and mask.
        // Reuse completed full-resolution allocations before growing either ring.
        const bool consumed = color && e.read_until && int32_t(t.index - e.index) > 0;
        if (!consumed && e.has_index && int32_t(t.index - e.index) < 3 && ms_since(e.qpc) < kDifferenceLifetimeMs) continue;
        if (!slot || e.qpc < slot->qpc) slot = &e;
    }
    if (empty && (!slot || (!color && slot->index != t.index))) slot = empty;
    if (!slot) return false;
    auto& e = *slot;
    if (e.snapshot) {
        const auto old = e.res->GetDesc();
        if (old.Width != width || old.Height != height || old.Format != format) bury(std::move(e.res));
    } else e = {};
    if (!e.res) {
        e.res = make_texture(width, height, format, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                     scene_tag ? L"HSF Reflex 2 picture before interpolation" :
                                     color ? L"HSF Reflex 2 tagged scene" :
                                     t.type == 0 ? L"HSF Reflex 2 tagged depth" : L"HSF Reflex 2 tagged motion");
        if (!e.res) { e = {}; return false; }
    }
    record_copy(t.list, t.resource, D3D12_RESOURCE_STATES(t.state), e.res.Get(), copy.use_box ? &copy.box : nullptr);
    e.state = kNpsr;
    if (color) std::fill_n(e.extent, 4, 0u);  // the snapshot already contains only the tagged display area
    else std::memcpy(e.extent, t.extent, sizeof(e.extent));
    e.snapshot = e.has_index = true;
    e.index = t.index;
    e.present = g_presents.load();
    e.qpc = qpc_now();
    e.scene_tag = scene_tag;
    e.source = source;
    e.origin = origin;
    e.read_until = 0;
    return true;
}

// The kept pairs go (frame generation stopped). Under g_tags_mutex.
void drop_foreign() {
    for (ForeignPairs* set : {&g_foreign, &g_pieces}) {
        for (auto& pair : set->tex)
            for (auto& t : pair)
                if (t) bury(std::move(t));
        set->book.Clear();
    }
    g_foreign_open = 0;
}

// Copies the picture in the game's own colours before (`with_hud` false) or after its HUD on the game's list; the two on one list make a pair (hud_pairs.h).
// g_pieces: the back buffer itself, before and after its first HUD pieces (kPieces).
bool copy_foreign(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, uint32_t said, bool with_hud, ForeignPairs& set, uint64_t key = 0) {
    const bool pieces = &set == &g_pieces;
    if (!saving_fg_tags() || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::shared_lock<std::shared_mutex> device(g_dev_lock, std::try_to_lock);
    if (!device.owns_lock() || !g_dev.ready.load()) return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || (dev.Get() != g_dev.dev.Get() && dev.Get() != g_dev.native)) return false;
    const auto d = texture->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 || d.MipLevels != 1) return false;
    auto format = d.Format;
    {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        if (!g_frame.bb_copy || d.Width != g_frame.w || d.Height != g_frame.h || (format_family(format) == format_family(g_frame.format)) != pieces) return false;
        if (pieces) format = typed_format(g_frame.format);
        // Only formats a view reads as they are (typeless ones would need a guess).
        if (!pieces && format != DXGI_FORMAT_R11G11B10_FLOAT && format != DXGI_FORMAT_R16G16B16A16_FLOAT && format != DXGI_FORMAT_R10G10B10A2_UNORM &&
            format != DXGI_FORMAT_R32G32B32A32_FLOAT && format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM) return false;
    }
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    const int64_t now = qpc_now(), oldest = now - int64_t(kDifferenceLifetimeMs * double(qpc_freq()) / 1000.0);
    const int slot = with_hud ? set.book.End(list) : set.book.Begin(list, said, now, oldest, g_dev.fence->GetCompletedValue());
    if (slot < 0) {
        if (!with_hud) ++set.no_slot;
        return false;
    }
    auto& copy = set.tex[slot][with_hud];
    if (copy) {
        const auto old = copy->GetDesc();
        if (old.Width != d.Width || old.Height != d.Height || old.Format != format) bury(std::move(copy));
    }
    if (!copy) copy = make_texture(uint32_t(d.Width), d.Height, format, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 picture in the game's colours");
    if (!copy) {
        set.book.Drop(slot);
        return false;
    }
    record_copy(list, texture, D3D12_RESOURCE_STATES(state), copy.Get(), nullptr);
    if (!with_hud) {
        set.key[slot] = key;
        ++g_foreign_open;
    }
    return true;
}

// How far in front of the camera it turns around (0: around itself).
float chosen_pivot() {
    switch (g_settings.pivot_mode) {
        case 0: return camera::pivot_estimate();
        case 2: return std::max(0.0f, g_settings.pivot_distance);
        default: return 0.0f;
    }
}

// The camera is a first-person one (it turns around itself).
bool first_person() {
    if (g_settings.pivot_mode == 1) return true;
    if (g_settings.pivot_mode == 2) return g_settings.pivot_distance < kThirdPersonPivot;
    int samples = 0;
    const float d = camera::pivot_estimate(&samples);
    return samples >= 5 && d < kThirdPersonPivot;
}

// Consume completed depth probes in submission order, even when their command
// allocators will not be reused for another few frames. Never wait for a probe.
void read_depth_probes(int oldest, uint64_t done) {
    auto& pivot = g_frame.depth_pivot;
    for (int i = 0; i < kSlots; ++i) {
        Slot& s = g_dev.slots[(oldest + i) % kSlots];
        if (!s.probe_qpc || !s.fence_value || s.fence_value > done) continue;
        void* ptr = nullptr;
        D3D12_RANGE range{4, kStatsBytes};
        if (SUCCEEDED(s.readback->Map(0, &range, &ptr)) && ptr) {
            const float tracked = pivot.tracked(s.probe_shot, s.probe_qpc);
            const float z = subject_distance(static_cast<const float*>(ptr) + 1, s.probe_near, s.probe_far, tracked);
            D3D12_RANGE none{0, 0};
            s.readback->Unmap(0, &none);
            pivot.observe(s.probe_shot, s.probe_qpc, z);
        }
        s.probe_qpc = 0;
    }
}

// The counts of a comparison whose list the GPU has finished.
void read_hud_score(int slot) {
    auto& w = g_score.pending[slot];
    if (!w.on) return;
    w.on = false;
    void* ptr = nullptr;
    const D3D12_RANGE range{SIZE_T(slot) * 32, SIZE_T(slot) * 32 + 32};
    if (!g_score.readback || FAILED(g_score.readback->Map(0, &range, &ptr)) || !ptr) return;
    const uint32_t* v = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(ptr) + slot * 32);
    const float share = w.total ? float(v[0]) / float(w.total) : 0.0f, held = w.total ? float(v[1]) / float(w.total) : 0.0f;
    const D3D12_RANGE none{0, 0};
    g_score.readback->Unmap(0, &none);
    ++g_score.pairs;
    g_score.share += share;
    g_score.share_most = std::max(g_score.share_most, share);
    g_score.held += held;
    g_score.held_most = std::max(g_score.held_most, held);
    if (!w.compared) return;
    ++g_score.compared;
    std::lock_guard<std::mutex> lock(hud::g_start_mutex);
    hud::g_start.Judge(w.key, share);
}

// Takes a free slot, resets its list and picks this frame's HUD-less picture, depth and camera.
// How good the guesses are. A turn that had to be guessed is kept until the game's camera for that moment is there, then compared with it: the turn that was used,
// and the one without holding back (the rule before), so that one run tells which is better. In pixels at the middle of the picture, after the limits: what is seen.
struct GuessCheck {
    struct Kept {
        bool on = false;
        CamParams cam;
        GameTarget target;
        View::Guess guess;
        uint32_t w = 0, h = 0;
    } kept[32];
    int next = 0;
    struct Sum {
        double off = 0.0, most = 0.0, beyond = 0.0;  // pixels: away from the camera that came; `beyond`: further than it went
        uint64_t times = 0;                          // more than 3 pixels beyond
        void add(double ex, double ey, double tx, double ty) {  // the guess, the truth
            const double error = std::hypot(ex - tx, ey - ty), length = std::hypot(ex, ey);
            off += error;
            most = std::max(most, error);
            const double past = length > 0.0 ? std::max(0.0, ((ex - tx) * ex + (ey - ty) * ey) / length) : 0.0;
            beyond += past;
            times += past > 3.0;
        }
    } used, held, before;
    double by_input = 0.0;
    uint64_t turned = 0, sent = 0, guessed = 0, checked = 0, still = 0, unknown = 0, by_turn = 0, by_mouse = 0, by_stick = 0;
    double ahead_ms = 0.0;
} g_guess;  // on the present thread

void keep_guess(const CamParams& c, const GameTarget& target, const View::Guess& guess, uint32_t w, uint32_t h) {
    ++g_guess.turned;
    if (!guess.on) return;
    ++g_guess.guessed;
    g_guess.ahead_ms += qpc_ms(guess.aim - guess.known);
    auto& k = g_guess.kept[g_guess.next];
    g_guess.next = (g_guess.next + 1) % int(std::size(g_guess.kept));
    if (k.on) ++g_guess.unknown;
    k.on = true;
    k.cam = c;
    k.target = target;
    k.guess = guess;
    k.w = w;
    k.h = h;
}

void check_guesses() {
    const int64_t now = qpc_now();
    for (auto& k : g_guess.kept) {
        if (!k.on) continue;
        camera::Motion m;
        camera::MotionOptions options;
        options.in_game = true;
        options.orbit = k.cam.orbit;
        options.depth_pivot = k.cam.depth_pivot;
        const bool ok = camera::motion_at(k.guess.aim, k.cam.base, true, m, options);
        if (ok && !m.sampled && now - k.guess.aim < qpc_freq() / 4) continue;  // not there yet
        k.on = false;
        if (!ok || !m.sampled) {  // a cut came, or no camera at all
            ++g_guess.unknown;
            continue;
        }
        const float tan_y = std::tan(k.cam.vfov * 0.5f), tan_x = tan_y * k.cam.aspect;
        const auto pixels = [&](float yaw, float pitch, double& x, double& y) {
            View v;
            v.yaw = yaw;
            v.pitch = pitch;
            v.valid = true;
            v = limit_game_view(k.cam, v, true);
            x = std::tan(double(v.yaw)) / (2.0 * tan_x) * k.w;
            y = std::tan(double(v.pitch)) / (2.0 * tan_y) * k.h;
        };
        double tx, ty, ux, uy, hx, hy, bx, by;
        pixels(m.yaw, m.pitch, tx, ty);
        pixels(k.guess.yaw, k.guess.pitch, ux, uy);
        pixels(k.guess.held_yaw, k.guess.held_pitch, hx, hy);
        pixels(k.guess.free_yaw, k.guess.free_pitch, bx, by);
        if (std::max({std::hypot(tx, ty), std::hypot(ux, uy), std::hypot(bx, by)}) < 0.5) {
            ++g_guess.still;
            continue;
        }
        ++g_guess.checked;
        g_guess.used.add(ux, uy, tx, ty);
        g_guess.held.add(hx, hy, tx, ty);
        g_guess.before.add(bx, by, tx, ty);
        g_guess.by_input += k.guess.by_input;
        const float hold = std::min({k.guess.hold_turn, k.guess.hold_mouse, k.guess.hold_stick});
        if (hold < 0.95f) ++(hold == k.guess.hold_mouse ? g_guess.by_mouse : hold == k.guess.hold_stick ? g_guess.by_stick : g_guess.by_turn);
    }
}

// Every 10 seconds, next to the other lines of frame generation.
void log_guesses() {
    auto& g = g_guess;
    if (g.turned) {
        const double n = g.checked ? double(g.checked) : 1.0;
        logf(Log::info, "turn guesses: %llu pictures with a turn, %llu past the game's newest camera when sent, %llu still at the last update (%.1f ms past it on average); "
             "%llu compared with the camera that came, %llu without movement, %llu never known",
             (unsigned long long)g.turned, (unsigned long long)g.sent, (unsigned long long)g.guessed, g.guessed ? g.ahead_ms / double(g.guessed) : 0.0,
             (unsigned long long)g.checked, (unsigned long long)g.still, (unsigned long long)g.unknown);
        if (g.checked) {
            logf(Log::info, "turn guesses, pixels off: now %.1f on average, most %.0f, too far by %.1f, more than 3 too far %llu times; without the input (the rule before): %.1f, most %.0f, "
                 "too far by %.1f, %llu times; without holding back either: %.1f, most %.0f, too far by %.1f, %llu times",
                 g.used.off / n, g.used.most, g.used.beyond / n, (unsigned long long)g.used.times, g.held.off / n, g.held.most, g.held.beyond / n, (unsigned long long)g.held.times,
                 g.before.off / n, g.before.most, g.before.beyond / n, (unsigned long long)g.before.times);
            const camera::Answered a = camera::answered();
            char side[2][180];
            for (int k = 0; k < 2; ++k) {
                if (a.ok[k])
                    std::snprintf(side[k], sizeof(side[k]), "%.0f ms late, %.0f%% carried over, %.4f degrees %s, trusted %.0f%%", a.lag_ms[k], a.carry[k] * 100.0f,
                                  a.gain[k], a.stick ? "a second at full stick" : "a count", a.share[k] * 100.0f);
                else
                    std::snprintf(side[k], sizeof(side[k]), "no match");
                if (a.stick && a.curve[k]) {
                    const size_t used = std::strlen(side[k]);
                    std::snprintf(side[k] + used, sizeof(side[k]) - used, " (response curve %d, ramp %d ms)", a.curve[k], a.ramp_ms[k]);
                }
            }
            logf(Log::info, "turn guesses, the input: %.0f%% of each guess came from it on average; the %s turns the camera sideways %s; up and down %s; held back %llu times for a slowing turn, "
                 "%llu for the mouse, %llu for the stick", g.by_input / n * 100.0, a.stick ? "stick" : "mouse", side[0], side[1],
                 (unsigned long long)g.by_turn, (unsigned long long)g.by_mouse, (unsigned long long)g.by_stick);
        }
    }
    g.used = g.held = g.before = {};
    g.by_input = 0.0;
    g.turned = g.sent = g.guessed = g.checked = g.still = g.unknown = g.by_turn = g.by_mouse = g.by_stick = 0;
    g.ahead_ms = 0.0;
}

bool begin_frame(Prep& p, WarpStatus& st) {
    const int slot_index = g_dev.next_slot;
    Slot& s = g_dev.slots[slot_index];
    uint64_t done = g_dev.fence->GetCompletedValue();
    if (done < s.fence_value) {
        g_dev.fence->SetEventOnCompletion(s.fence_value, g_dev.fence_event);
        if (WaitForSingleObject(g_dev.fence_event, 100) != WAIT_OBJECT_0) {
            std::snprintf(st.state, sizeof(st.state), "skipped a frame: the GPU is more than %d frames behind", kSlots);
            return false;
        }
        done = g_dev.fence->GetCompletedValue();
    }
    g_dev.next_slot = (slot_index + 1) % kSlots;
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        s.active = false;
        if (s.turned) trace_picture(s, p.w);
        if (s.turned) keep_guess(s.cam, s.target, s.guess, p.w, p.h);
        s.turned = false;
    }
    for (auto& r : s.held) r.Reset();
    read_depth_probes(slot_index, done);
    read_hud_score(slot_index);
    if (s.stats_pending) {
        void* ptr = nullptr;
        D3D12_RANGE range{0, kStatsAlloc};
        if (SUCCEEDED(s.readback->Map(0, &range, &ptr)) && ptr) {
            const uint32_t n = *static_cast<const uint32_t*>(ptr);
            const uint32_t wide = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(ptr) + kWideOffset);
            D3D12_RANGE none{0, 0};
            s.readback->Unmap(0, &none);
            g_last_coverage = s.stats_pixels ? float(n) / float(s.stats_pixels) : 0.0f;
            const bool within = g_last_coverage <= g_settings.hud_max_coverage;
            if (g_fg.on) {
                if (!within) ++g_fg.rejected;
                if (!s.stats_native && s.stats_pixels) {
                    const float share = float(wide) / float(s.stats_pixels);
                    g_fg.wide_sum += share;
                    g_fg.wide_max = std::max(g_fg.wide_max, share);
                    ++g_fg.wide_n;
                    if (share > kWideShare) ++g_fg.wide_frames;
                    g_soft_bits = (g_soft_bits << 1) | (share > kNetShare ? 1u : 0u);
                    if (std::popcount(g_soft_bits) >= 3) g_soft_until = qpc_now() + qpc_freq() * 3;
                }
                if (!s.stats_native && s.stats_source != HudSource::streamline) count_origin(s.stats_source, s.stats_origin, within, g_last_coverage);
                if (!s.stats_native) judge_copy(s.stats_source, within, g_last_coverage);
                if (s.stats_native && g_fg.by_index && g_fg.index - s.stats_index <= kSlots) {
                    g_fg.menu.observe(s.stats_index, !within);
                    g_big_ui_until = g_fg.menu.paused ? p.frame + 16 : 0;
                }
            } else {
                const int src = std::clamp(int(s.stats_source), 0, kHudSources - 1);
                if (within && g_last_coverage >= kRealHud) g_hud_proven[src] = true;
                int verdict = 0;
                if (within) {
                    g_big_ui_until = 0;
                } else if (g_hud_proven[src]) {
                    verdict = 1;
                    g_big_ui_until = p.frame + 8;
                } else {
                    verdict = 2;
                    g_hud_untrusted_until = p.frame + 60;
                }
                log_hud_measurement(s.stats_source, g_last_coverage, verdict, p.frame);
            }
        }
        s.stats_pending = false;
    }
    if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), nullptr))) {
        std::snprintf(st.state, sizeof(st.state), "could not reset the command list");
        return false;
    }
    p.slot = &s;
    p.slot_index = slot_index;
    p.base = UINT(slot_index) * kSlotDescriptors;
    p.L = s.list.Get();
    p.generated = g_fg.cadence.generated();
    p.fg_t = g_fg.cadence.fraction();

    // The presented frame's Streamline index (its Reflex PRESENT_START marker), to find its own tags and camera:
    // a game that renders ahead of its present may already have tagged the next frame.
    p.by_index = g_fg.by_index;
    p.present_index = g_fg.index;
    pick_camera(p);

    // This frame's HUD-less picture: the Streamline tag (valid until present: copied now), else a copy the
    // game's own command lists made before the HUD. A tag of this very frame wins; a copy made in this frame wins
    // over a tag from long ago (a game may tag its HUD-less texture once, see the log).
    Frame& f = g_frame;
    if (g_fg.on) {
        if (!p.by_index || !g_settings.hud_enable || !g_settings.hud_streamline ||
            (f.color_ok && ms_since(f.color_time) > kDifferenceLifetimeMs))
            f.last_ui_ok = f.previous_ok = f.color_ok = false;
        else if (f.last_ui_ok && ms_since(f.mask_time) > kDifferenceLifetimeMs)
            f.last_ui_ok = f.previous_ok = false;
        if (g_settings.hud_enable && g_settings.hud_streamline && p.by_index && ensure_fg_snapshots()) {
            // This game frame's HUD-less picture and UI alpha, once per group (see pick_fg_tag).
            const uint32_t place = g_fg.cadence.place;
            const bool own_color = f.color_ok && f.color_index == p.present_index;
            if (own_color) p.scene_tag = f.scene_tag;
            if (!own_color) {
                TagEntry tag;
                const FgTag got = pick_fg_tag(g_tags_hudless, p.present_index, place, tag);
                count_fg_tag(got, place);
                if (got == FgTag::found || got == FgTag::late) {
                    p.sl_copy = hud_copy(tag.res.Get(), tag.extent);
                    if (p.sl_copy.ok) {
                        if (tag.snapshot) {
                            ++g_fg.tag_copied;
                            p.scene_tag = tag.qpc;
                        }
                        p.sl_res = tag.res;
                        p.sl_state = tag.state;
                        f.color_source = tag.source;
                        f.color_origin = tag.origin;
                        if (tag.source == HudSource::pattern_backbuffer && g_settings.hud_pieces && copy_skip_now() >= 2) {
                            std::lock_guard<std::mutex> lock(g_tags_mutex);
                            const int k = g_pieces.book.Take(p.present_index, qpc_now() - int64_t(kDifferenceLifetimeMs * double(qpc_freq()) / 1000.0), g_dev.fence_next + 1);
                            if (k >= 0 && g_pieces.tex[k][0] && g_pieces.tex[k][1]) {
                                p.foreign_before.res = g_pieces.tex[k][0];
                                p.foreign_after.res = g_pieces.tex[k][1];
                                p.pieces = true;
                            }
                        }
                        // The same frame's picture right after its HUD draw: with the HUD-less copy, a pair that differs only by the HUD.
                        TagEntry pic;
                        const FgTag with_hud = g_settings.hud_pair ? pick_fg_tag(g_tags_hud_pic, p.present_index, place, pic) : FgTag::none;
                        if ((with_hud == FgTag::found || with_hud == FgTag::late) && pic.snapshot && hud_copy(pic.res.Get(), pic.extent).ok)
                            p.hud_pic = pic;
                    }
                }
            }
            // Else the HUD drawn onto a picture in the game's own colours: the frame's HUD-less picture is rebuilt from the copies before and with it.
            // Only on the group's last picture, the game's own frame: the rebuilt picture takes its colours from the picture on screen, and the HUD mask and the fill
            // after the warp need the game's frame. Rebuilt from a generated picture, a third to two thirds of the screen passed for HUD while the camera turned, and the
            // fill took its pixels from the wrong place (2026-12-22, RE Village). Generated pictures go on with the frame before.
            if (!own_color && g_fg.cadence.original() && !p.sl_res && g_settings.hud_enable && g_dev.pso_foreign_clear) {
                std::lock_guard<std::mutex> lock(g_tags_mutex);
                const int64_t oldest = qpc_now() - int64_t(kDifferenceLifetimeMs * double(qpc_freq()) / 1000.0);
                const int k = g_foreign.book.Take(p.present_index, oldest, g_dev.fence_next + 1);
                if (k >= 0 && g_foreign.tex[k][0] && g_foreign.tex[k][1] && g_foreign.tex[k][0]->GetDesc().Format == g_foreign.tex[k][1]->GetDesc().Format) {
                    p.foreign_before.res = g_foreign.tex[k][0];
                    p.foreign_after.res = g_foreign.tex[k][1];
                    p.foreign = true;
                    p.score_key = g_foreign.key[k];
                    p.scene_tag = g_foreign.book[k].time;
                    f.color_source = HudSource::pattern_merge;
                    f.color_origin = {};
                    ++g_foreign.taken;
                }
            }
            const bool own = own_color || p.sl_res != nullptr || p.foreign;
            const bool own_mask = f.last_ui_ok && f.native_ui && f.mask_index == p.present_index;
            if (own && !own_mask && !pick_ui(p, g_tags_alpha, true)) pick_ui(p, g_tags_ui, false);
            // Else the HUD-less picture of a frame before: the scene behind the HUD a frame or two earlier.
            if (own || (f.color_ok && uint32_t(p.present_index - f.color_index) <= kFgReuse)) {
                p.hudless = f.fg_color.Get();
                p.hud_source = f.color_source;
                p.hud_match = own ? 2 : 1;
                p.sl_has_index = true;
                p.sl_index = own ? p.present_index : f.color_index;
            }
        }
    } else {
        TagEntry tag;
        const int got = g_settings.hud_enable && g_settings.hud_streamline
                            ? pick_tag(g_tags_hudless, p.frame, p.by_index, p.present_index, tag, true)
                            : 0;
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        const int k = g_hud_latest.load();
        const bool have = g_settings.hud_enable && k >= 0 && g_hud_frame[k].load() == p.frame;
        int hud_k = -1;
        bool tag_wins = false;
        if (got) tag_wins = tag.stale ? !have : !(have && g_hud_source[k].load() >= int(HudSource::streamline));
        HudCopy copy;
        if (tag_wins) copy = hud_copy(tag.res.Get(), tag.extent);
        if (tag_wins && copy.ok) {
            p.sl_res = tag.res;
            p.sl_state = tag.state;
            p.sl_has_index = tag.has_index;
            p.sl_index = tag.index;
            p.sl_stale = tag.stale;
            p.sl_copy = copy;
            p.hud_match = got;
            hud_k = have ? k : ((k + 1) & 1);
            g_hud_frame[hud_k] = p.frame;
            g_hud_source[hud_k] = int(HudSource::streamline);
            g_hud_latest = hud_k;
            p.hud_source = HudSource::streamline;
        } else if (have) {
            hud_k = k;
            p.hud_source = HudSource(g_hud_source[k].load());
        }
        if (hud_k >= 0) p.hudless = f.hud[hud_k].Get();
    }

    // Depth: the Streamline depth tag, else the newest DLSS depth copy (also what the weapon mask uses). With frame
    // generation: the group's snapshot, else its game frame's tag, else the snapshot of a frame before.
    if (g_settings.use_depth && !p.cam.ngx && !g_fg.on) {
        p.depth_match = pick_tag(g_tags_depth, p.frame, p.by_index, p.present_index, p.sl_depth);
    } else if (g_settings.use_depth && !p.cam.ngx && p.by_index) {
        if (f.depth_ok && f.depth_index == p.present_index) {
            p.fg_depth_cached = true;
            p.depth_match = 2;
        } else {
            const FgTag got = pick_fg_tag(g_tags_depth, p.present_index, g_fg.cadence.place, p.sl_depth);
            if (got == FgTag::found || got == FgTag::late) {
                p.depth_match = 2;
            } else {
                p.sl_depth = TagEntry{};
                if (f.depth_ok && uint32_t(p.present_index - f.depth_index) <= kFgReuse) {
                    p.fg_depth_cached = true;
                    p.depth_match = 1;
                }
            }
        }
    }
    if (g_settings.weapon_mask || (g_settings.use_depth && !p.depth_match)) {
        std::lock_guard<std::mutex> lock(g_depth_mutex);
        const int k = depth_copy_for(p);
        if (k >= 0 && g_depth[k].tex && g_depth[k].frame != ~0ull &&
            (p.grouped_camera || (p.by_index && g_depth[k].game_frame == p.present_index) || g_depth[k].frame + 2 >= p.frame)) {
            p.depth_tex = g_depth[k].tex;
            p.depth_w = g_depth[k].w;
            p.depth_h = g_depth[k].h;
            p.depth_inverted = g_depth[k].inverted;
            p.own_copy = p.by_index && g_depth[k].game_frame == p.present_index;
        }
    }
    st.depth_seen = p.depth_tex != nullptr || p.depth_match != 0;

    // The warp's projection: its near plane at the game's (not much closer than the pivot needs, for depth
    // precision), a range of a few thousand times that.
    p.orbit = chosen_pivot();
    if (current_direct_camera(p) && p.depth_tex && g_settings.pivot_mode == 0 &&
        character_protection(g_settings) && !first_person() && p.orbit < kThirdPersonPivot) {
        const float z = f.depth_pivot.get(p.cam);
        if (z >= kThirdPersonPivot) {
            p.orbit = z;
            p.depth_pivot = true;
        }
    }
    float near_o = p.cam_match && p.cam.depth_ok ? p.cam.near_dist : 0.1f;
    near_o = std::clamp(std::max(near_o, p.orbit * 0.02f), 1e-4f, 100.0f);
    p.near_o = near_o;
    p.far_o = std::max(near_o * 4000.0f, p.orbit * 200.0f);

    // ReShade.log: the first frames, and again now and then (what the HUD and depth handling use changes).
    static int logged = 0;
    static int64_t last_logged = 0;
    if ((logged < 3 || ms_since(last_logged) > 60000.0) && (p.hud_match || p.depth_match || p.hudless)) {
        ++logged;
        last_logged = qpc_now();
        const auto describe = [](int match, bool has, uint32_t index, char* out, size_t n) {
            if (!match)
                std::snprintf(out, n, "none");
            else if (has)
                std::snprintf(out, n, "frame %u (%s)", index, match == 2 ? "the presented one" : "newest");
            else
                std::snprintf(out, n, "newest (no frame token)");
        };
        char hud[96], depth[64], cam[64];
        describe(p.hud_match, p.sl_has_index, p.sl_index, hud, sizeof(hud));
        if (p.sl_stale) std::snprintf(hud + std::strlen(hud), sizeof(hud) - std::strlen(hud), ", tagged long ago");
        if (p.sl_copy.use_box)
            std::snprintf(hud + std::strlen(hud), sizeof(hud) - std::strlen(hud), ", area %ux%u at %u,%u", p.sl_copy.box.right - p.sl_copy.box.left,
                          p.sl_copy.box.bottom - p.sl_copy.box.top, p.sl_copy.box.left, p.sl_copy.box.top);
        if (p.fg_depth_cached)
            std::snprintf(depth, sizeof(depth), "frame %u (cached)", f.depth_index);
        else
            describe(p.depth_match, p.sl_depth.has_index, p.sl_depth.index, depth, sizeof(depth));
        describe(p.cam_match, p.cam.has_index, p.cam.index, cam, sizeof(cam));
        char presented[48] = "unknown (no Reflex marker)";
        if (p.by_index) std::snprintf(presented, sizeof(presented), "%u", p.present_index);
        logf(Log::info,
             "capture: presented frame %s; HUD-less picture: %s; Streamline HUD-less tag: %s; depth tag: %s; camera: %s; Reflex present markers "
             "not the game's, ignored: %llu of other swap chains",
             presented, p.hudless ? hud_source_name(p.hud_source) : "none", hud, depth, cam,
             static_cast<unsigned long long>(hooks::g_info.foreign_present_markers.load()));
    }
    return true;
}

// Consume a vector texture only while the matching depth can also be read. Do not transition a game texture
// with an unknown state or interpret a packed/biased vector format as floating point motion.
bool character_motion(const Prep& p, TagEntry& tag, uint32_t& width, uint32_t& height) {
    if (!p.cam.motion_ok || p.depth_source != DepthSource::streamline || p.depth_match != 2 || p.fg_depth_cached ||
        !p.by_index || !p.cam.has_index || p.cam.index != p.present_index) return false;
    if (g_fg.on) {
        const FgTag got = pick_fg_tag(g_tags_motion, p.present_index, g_fg.cadence.place, tag);
        if (got != FgTag::found && got != FgTag::late) return false;
    } else if (pick_tag(g_tags_motion, p.frame, true, p.present_index, tag) != 2) {
        return false;
    }
    const auto d = tag.res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || !(tag.state & kNpsr) ||
        (d.Format != DXGI_FORMAT_R16G16_FLOAT && d.Format != DXGI_FORMAT_R32G32_FLOAT) || tag.extent[0] || tag.extent[1])
        return false;
    const uint32_t w = tag.extent[2] ? tag.extent[2] : uint32_t(d.Width);
    const uint32_t h = tag.extent[3] ? tag.extent[3] : d.Height;
    if (w > d.Width || h > d.Height || !w || !h) return false;
    width = w;
    height = h;
    return true;
}

// Shared by ordinary and generated pictures.
// The mask also limits how much character colour bleeds into the background during an orbit.
void record_character_mask(Prep& p, ID3D12Resource* depth, ID3D12Resource* mask) {
    const bool paired = p.cam_match == 2 || (current_direct_camera(p) && p.depth_source == DepthSource::dlss);
    if (!character_protection(g_settings) || !paired || p.depth_source == DepthSource::none || !(p.orbit >= kThirdPersonPivot)) return;
    Frame& f = g_frame;
    auto* L = p.L;
    p.masked = p.character_mask = true;
    const bool own_snapshot = g_fg.on && f.depth_ok && f.depth_index == p.present_index;
    if (p.fg_depth_cached && own_snapshot && f.character_ok) {
        record_copy(L, f.fg_character.Get(), kNpsr, mask, nullptr, kAllSrv);
        p.character_motion = f.character_motion;
        return;
    }

    struct {
        uint32_t w, h;
        float near_o, far_o, pivot, lin_a, lin_b;
        uint32_t radius, mv_w, mv_h;
        float scale[2], to_previous[16];
        uint32_t depth_pivot;
    } c{p.w, p.h, p.near_o, p.far_o, p.orbit, p.cam.lin_a, p.cam.lin_b, p.h >= 1080 ? 2u : 1u};
    static_assert(sizeof(c) == 29 * sizeof(uint32_t));
    c.depth_pivot = p.depth_pivot;
    TagEntry tag;
    p.character_motion = character_motion(p, tag, c.mv_w, c.mv_h);
    if (p.character_motion) {
        std::memcpy(c.scale, p.cam.mv_scale, sizeof(c.scale));
        std::memcpy(c.to_previous, p.cam.clip_to_prev, sizeof(c.to_previous));
        p.slot->held[5] = tag.res;
    }
    write_srv(p.base + kMaskSrv, depth, kWarpDepthFormat);
    write_srv(p.base + kMaskSrv + 1, p.character_motion ? tag.res.Get() : nullptr,
              p.character_motion ? tag.res->GetDesc().Format : DXGI_FORMAT_R16G16_FLOAT);
    L->SetPipelineState(g_dev.pso_character_mask.Get());
    L->SetComputeRoot32BitConstants(0, 29, &c, 0);
    L->SetComputeRootDescriptorTable(1, gpu_at(p.base + kMaskSrv));
    L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kMaskUav));
    barrier(L, mask, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
    // Character memory: parts found in recent masks stay held for about 0.15 s.
    if (g_settings.character_memory && g_dev.pso_character_hold) {
        if (!f.character_hold)
            f.character_hold = make_texture(p.w, p.h, kMaskFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            L"HSF Reflex 2 character memory");
        if (f.character_hold) {
            const int64_t now = qpc_now();
            const double dt = f.character_hold_qpc ? qpc_ms(now - f.character_hold_qpc) / 1000.0 : 1.0;
            f.character_hold_qpc = now;
            struct {
                uint32_t w, h;
                float keep;
                uint32_t pad;
            } k{p.w, p.h, dt < 0.5 ? float(std::pow(0.5, dt / 0.15)) : 0.0f, 0};
            write_uav(p.base + kMaskUav + 1, f.character_hold.Get(), kMaskFormat);
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = mask;
            L->ResourceBarrier(1, &u);
            L->SetPipelineState(g_dev.pso_character_hold.Get());
            L->SetComputeRoot32BitConstants(0, 4, &k, 0);
            L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kMaskUav));
            L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
            u.UAV.pResource = f.character_hold.Get();
            L->ResourceBarrier(1, &u);
        }
    }
    barrier(L, mask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
    if (own_snapshot && p.depth_source == DepthSource::streamline) {
        if (!f.fg_character) f.fg_character = make_texture(p.w, p.h, kMaskFormat, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                                          L"HSF Reflex 2 FG character mask");
        if (f.fg_character) {
            record_copy(L, mask, kAllSrv, f.fg_character.Get());
            f.character_ok = true;
            f.character_motion = p.character_motion;
        }
    }
    static int64_t last_log = 0;
    if (ms_since(last_log) > 10000.0) {
        logf(Log::info, "third-person protection: frame %u, pivot %.2f, depth match %d, motion %ux%u, scale %g,%g, FG %d",
             p.present_index, p.orbit, p.depth_match, c.mv_w, c.mv_h, c.scale[0], c.scale[1], int(g_fg.on));
        last_log = qpc_now();
    }
}

// In a long group the estimated original may still be interpolated. Retain one adjacent
// difference mask so the GPU can reject a scene-wide mismatch without waiting for readback.
void prepare_fg_mask(Frame& f, uint32_t index, bool native) {
    if (!native && f.last_ui_ok && !f.native_ui && index == f.mask_index) return;  // late draw replaces an estimate
    f.previous_ok = false;
    if (native || !f.last_ui_ok || f.native_ui || index != f.mask_index + 1) return;
    if (!f.previous_ui)
        f.previous_ui = make_texture(f.w, f.h, kFgLayerFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     kAllSrv, L"HSF Reflex 2 previous FG HUD mask");
    if (!f.previous_ui) return;
    f.last_ui.Swap(f.previous_ui);
    std::swap(f.last_see, f.previous_see);
    f.mask_slot ^= 1;
    f.previous_index = f.mask_index;
    f.previous_ok = true;
}

// Which of the things drawn since the picture was copied stay on the screen while the camera turns (kHudSteady): this frame's are compared with an earlier frame's once the
// camera has turned far enough between the two. True: g_score.steady is there for kForeign.
bool record_hud_steady(Prep& p) {
    constexpr float kLeastTurn = 40.0f;  // pixels at the middle of the picture: ten cells, so that a long bar of the HUD does not only move onto itself
    HudScoring& w = g_score;
    if (!g_settings.hud_finder || !g_dev.pso_score_mark || !p.foreign) return false;
    const uint32_t cw = (p.w + 3) / 4, ch = (p.h + 3) / 4, bw = (cw + 7) / 8, bh = (ch + 7) / 8, cell_bytes = cw * ch * 4, sum_bytes = 16 + bw * bh * 16;
    if (!w.sums || w.cw != cw || w.ch != ch) {
        const auto fresh = [](ComPtr<ID3D12Resource>& b, UINT64 bytes) {
            if (b) bury(std::move(b));
            b = make_buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, L"HSF Reflex 2 HUD cells");
        };
        fresh(w.cells[0], cell_bytes);
        fresh(w.cells[1], cell_bytes);
        fresh(w.steady, shaders::kHudSteadyParts * cell_bytes);
        fresh(w.sums, sum_bytes);
        if (!w.readback)
            w.readback = make_buffer(32 * kSlots, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"HSF Reflex 2 HUD counts readback");
        w.have = false;
        w.cw = cw;
        w.ch = ch;
    }
    if (!w.cells[0] || !w.cells[1] || !w.steady || !w.sums || !w.readback) return false;
    const bool camera = p.cam_match == 2 && p.cam.orientation_ok && p.cam.vfov > 0.05f && p.cam.vfov < 3.0f && !p.cam.ngx;
    const float ty = camera ? std::tan(p.cam.vfov * 0.5f) : 1.0f, tx = ty * float(p.w) / float(p.h);
    const camera::Pose pose = camera ? camera::pose_of(p.cam) : camera::Pose{};
    const int64_t now = qpc_now();
    bool compare = false, keep = false;  // keep: the earlier frame stays the one to compare with, the camera has not turned far enough yet
    float rest = 0.0f;                   // the camera rests: seconds since the last frame
    camera::Shift turn;
    if (!camera) {
        ++w.no_camera;
        w.have = false;
    } else if (w.have && qpc_ms(now - w.time) < 600.0) {
        turn = camera::step_between(w.pose, pose);
        const float px = turn.ok ? std::hypot(std::tan(turn.yaw) / tx * 0.5f * float(p.w), std::tan(turn.pitch) / ty * 0.5f * float(p.h)) : 1e9f;
        if (px < kLeastTurn) {
            keep = true;
            ++w.small_turn;
            if (px < 3.0f) rest = std::min(0.1f, float(qpc_ms(now - w.last)) * 0.001f);
        } else if (std::fabs(turn.yaw) > 0.45f * std::atan(tx) * 2.0f || std::fabs(turn.pitch) > 0.45f * std::atan(ty) * 2.0f || !turn.ok) {
            ++w.cut;  // hardly any scenery in common
        } else {
            compare = true;
            w.turn_px += px;
        }
    }
    w.last = now;
    ID3D12GraphicsCommandList* L = p.L;
    const int cur = w.kept ^ 1;
    const DXGI_FORMAT pic = p.foreign_before.res->GetDesc().Format;
    write_srv(p.base + kScoreSrv + 0, p.foreign_before.res.Get(), pic);
    write_srv(p.base + kScoreSrv + 1, p.foreign_after.res.Get(), pic);
    write_uav_raw(p.base + kScoreUav + 0, w.cells[cur].Get(), cell_bytes);
    write_uav_raw(p.base + kScoreUav + 1, w.cells[w.kept].Get(), cell_bytes);
    write_uav_raw(p.base + kScoreUav + 2, w.steady.Get(), shaders::kHudSteadyParts * cell_bytes);
    write_uav_raw(p.base + kScoreUav + 3, w.sums.Get(), sum_bytes);
    barrier(L, w.sums.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyBufferRegion(w.sums.Get(), 0, g_dev.zeros.Get(), 0, 16);
    barrier(L, w.sums.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    struct {
        uint32_t w, h, cw, ch;
        float tx, ty, yaw, pitch;
        uint32_t compare;
        float rest;
        uint32_t pad[2];
    } c{p.w, p.h, cw, ch, tx, ty, turn.yaw, turn.pitch, compare ? 1u : 0u, rest, {}};
    L->SetComputeRoot32BitConstants(0, 12, &c, 0);
    L->SetComputeRootDescriptorTable(1, gpu_at(p.base + kScoreSrv));
    L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kScoreUav));
    D3D12_RESOURCE_BARRIER all{};
    all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    const auto pass = [&](ID3D12PipelineState* pso) {
        L->SetPipelineState(pso);
        L->Dispatch(bw, bh, 1);
        L->ResourceBarrier(1, &all);
    };
    pass(g_dev.pso_score_mark.Get());
    if (compare) pass(g_dev.pso_score_block.Get());
    pass(g_dev.pso_score_label.Get());
    pass(g_dev.pso_score_link.Get());
    pass(g_dev.pso_score_tally.Get());
    pass(g_dev.pso_score_settle.Get());
    pass(g_dev.pso_score_hold.Get());
    barrier(L, w.sums.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    L->CopyBufferRegion(w.readback.Get(), UINT64(p.slot_index) * 32, w.sums.Get(), 0, 16);
    barrier(L, w.sums.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    w.pending[p.slot_index] = {true, compare, p.score_key, cw * ch};
    if (!keep && camera) {
        w.kept = cur;
        w.have = true;
        w.pose = pose;
        w.time = now;
    }
    return true;
}

void log_hud_score() {
    HudScoring& w = g_score;
    if (w.pairs)
        logf(Log::info, "HUD, what stays on the screen, last 10 s: %llu pairs read, %.2f%% of the screen drawn over after the copy on average, at most %.2f%%; %.2f%% of the screen stays and "
             "is held still, at most %.2f%% (the rest goes with the scenery); %llu compared after a turn of %.0f pixels on average, %llu waited for a longer turn, %llu turned too far, "
             "%llu without a camera", (unsigned long long)w.pairs, 100.0 * w.share / double(w.pairs), 100.0f * w.share_most, 100.0 * w.held / double(w.pairs), 100.0f * w.held_most,
             (unsigned long long)w.compared, w.compared ? w.turn_px / double(w.compared) : 0.0, (unsigned long long)w.small_turn, (unsigned long long)w.cut, (unsigned long long)w.no_camera);
    w.pairs = w.compared = w.no_camera = w.small_turn = w.cut = 0;
    w.share = w.held = w.turn_px = 0.0;
    w.share_most = w.held_most = 0.0f;
}

// Frame copy, HUD-less copy, the warp's depth (into `depth_target`), HUD layer (into `ui_target`) and no-warp
// mask (into `mask_target`). The back buffer goes from t_bb_state (PRESENT at the present event) to `bb_after`.
void record_common(Prep& p, ID3D12Resource* ui_target, ID3D12Resource* mask_target, ID3D12Resource* depth_target,
                   D3D12_RESOURCE_STATES bb_after) {
    Frame& f = g_frame;
    Slot& s = *p.slot;
    ID3D12GraphicsCommandList* L = p.L;
    const UINT base = p.base;
    const DXGI_FORMAT view_format = typed_format(f.format);

    // Descriptors of this slot (the GPU reads them when it runs the list).
    write_srv(base + kCovSrv + 0, f.bb_copy.Get(), view_format);
    write_srv(base + kCovSrv + 1, p.hudless, view_format);  // (null when there is none)
    write_srv(base + kCovSrv + 2, p.sl_ui.res.Get(), p.sl_ui.res ? p.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM);
    write_uav(base + kCovUav + 0, g_fg.on ? nullptr : ui_target, kWarpFormat);
    write_uav_raw(base + kCovUav + 1, s.stats.Get(), kStatsAlloc);
    if (p.depth_tex) write_srv(base + kMaskSrv + 0, p.depth_tex.Get(), kDepthCopyFormat);
    // The first-person passes bind the same table. Drop a previous capture's motion SRV when the slot is reused.
    write_srv(base + kMaskSrv + 1, nullptr, DXGI_FORMAT_R16G16_FLOAT);
    write_uav(base + kMaskUav + 0, mask_target, kMaskFormat);
    write_uav(base + kFillUav + 0, depth_target, kWarpDepthFormat);

    // 1. Copy of the finished frame.
    {
        D3D12_RESOURCE_BARRIER b[2] = {transition(p.bb, t_bb_state, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(f.bb_copy.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_DEST)};
        L->ResourceBarrier(2, b);
        L->CopyResource(f.bb_copy.Get(), p.bb);
        D3D12_RESOURCE_BARRIER a[2] = {transition(p.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, bb_after),
                                       transition(f.bb_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kNpsr)};
        L->ResourceBarrier(2, a);
    }
    // 2. A Streamline HUD-less tag or its private, frame-indexed copy.
    if (p.sl_res) {
        record_copy(L, p.sl_res.Get(), p.sl_state, p.hudless, p.sl_copy.use_box ? &p.sl_copy.box : nullptr);
        s.held[0] = p.sl_res;
        if (g_fg.on) {
            f.color_ok = true;
            f.color_index = p.present_index;
            f.scene_tag = p.scene_tag;
        }
        ++g_captures[int(HudSource::streamline)];
    }
    // 2a. Or the HUD-less picture rebuilt in the frame's colours from the game's own picture before and with its HUD (kForeign).
    else if (p.foreign && p.hudless) {
        if (!f.foreign_out || f.foreign_out->GetDesc().Format != typed_format(f.format))
            f.foreign_out = make_texture(f.w, f.h, typed_format(f.format), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"HSF Reflex 2 HUD-less picture (rebuilt)");
        if (f.foreign_out) {
            const bool steady = p.hud_known = record_hud_steady(p);
            // The finished frame has HSF's and ReShade's menus in it. Left in the rebuilt picture they came back at the edge a turn uncovers, a second time beside the
            // still ones (2026-12-22, RE Village), and spoiled the colour tables. The HUD mask compares the same picture, or the menus would be HUD.
            ID3D12Resource* const finished = g_fg.on && g_settings.debug_view == 0 ? scrub_overlay(L, s, UINT(p.slot_index), f.bb_copy.Get(), kNpsr, p.w, p.h, true) : f.bb_copy.Get();
            const DXGI_FORMAT finished_view = finished == f.bb_copy.Get() ? view_format : kWarpFormat;
            write_srv(base + kCovSrv + 0, finished, finished_view);
            const DXGI_FORMAT pic = p.foreign_before.res->GetDesc().Format;
            write_srv(base + kForeignSrv + 0, p.foreign_before.res.Get(), pic);
            write_srv(base + kForeignSrv + 1, p.foreign_after.res.Get(), pic);
            write_srv(base + kForeignSrv + 2, finished, finished_view);
            write_uav(base + kForeignUav + 0, f.foreign_out.Get(), typed_format(f.format));
            write_uav_raw(base + kForeignUav + 1, g_dev.foreign_bins.Get(), 3 * 256 * 8);
            write_uav_raw(base + kForeignUav + 2, steady ? g_score.steady.Get() : nullptr, steady ? g_score.cw * g_score.ch * 4 : 4);
            ID3D12DescriptorHeap* fh[] = {g_dev.heap.Get()};
            L->SetDescriptorHeaps(1, fh);
            L->SetComputeRootSignature(g_dev.cs_rs.Get());
            const uint32_t size[3] = {p.w, p.h, steady ? 1u : 0u};
            L->SetComputeRoot32BitConstants(0, 3, size, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kForeignSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kForeignUav));
            D3D12_RESOURCE_BARRIER u = {};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = g_dev.foreign_bins.Get();
            barrier(L, f.foreign_out.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->SetPipelineState(g_dev.pso_foreign_clear.Get());
            L->Dispatch(6, 1, 1);
            L->ResourceBarrier(1, &u);
            L->SetPipelineState(g_dev.pso_foreign_gather.Get());
            L->Dispatch((p.w / 2 + 16) / 16, (p.h / 2 + 16) / 16, 1);
            L->ResourceBarrier(1, &u);
            L->SetPipelineState(g_dev.pso_foreign_build.Get());
            L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
            barrier(L, f.foreign_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            record_copy(L, f.foreign_out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, p.hudless);
            barrier(L, f.foreign_out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kNpsr);
            if (g_fg.on) {
                f.color_ok = true;
                f.color_index = p.present_index;
                f.scene_tag = p.scene_tag;
            }
            ++g_captures[int(HudSource::pattern_merge)];
        }
    }
    // 2a'. The HUD pieces the game drew ahead of a screen effect are still in that copy: taken out (kPieces).
    if (p.pieces && p.sl_res && p.hudless && g_dev.pso_pieces_build && g_dev.foreign_bins) {
        const DXGI_FORMAT typed = typed_format(f.format);
        if (!f.foreign_out || f.foreign_out->GetDesc().Format != typed)
            f.foreign_out = make_texture(f.w, f.h, typed, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"HSF Reflex 2 HUD-less picture (rebuilt)");
        if (f.foreign_out) {
            write_srv(base + kForeignSrv + 0, p.foreign_before.res.Get(), typed);
            write_srv(base + kForeignSrv + 1, p.foreign_after.res.Get(), typed);
            write_srv(base + kForeignSrv + 2, p.hudless, typed);
            write_uav(base + kForeignUav + 0, f.foreign_out.Get(), typed);
            write_uav_raw(base + kForeignUav + 1, g_dev.foreign_bins.Get(), 3 * 256 * 8);
            ID3D12DescriptorHeap* fh[] = {g_dev.heap.Get()};
            L->SetDescriptorHeaps(1, fh);
            L->SetComputeRootSignature(g_dev.cs_rs.Get());
            const uint32_t size[2] = {p.w, p.h};
            L->SetComputeRoot32BitConstants(0, 2, size, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kForeignSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kForeignUav));
            D3D12_RESOURCE_BARRIER u = {};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = g_dev.foreign_bins.Get();
            barrier(L, f.foreign_out.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->SetPipelineState(g_dev.pso_foreign_clear.Get());
            L->Dispatch(6, 1, 1);
            L->ResourceBarrier(1, &u);
            L->SetPipelineState(g_dev.pso_pieces_count.Get());
            L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
            L->ResourceBarrier(1, &u);
            L->SetPipelineState(g_dev.pso_pieces_build.Get());
            L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
            barrier(L, f.foreign_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            record_copy(L, f.foreign_out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, p.hudless);
            barrier(L, f.foreign_out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kNpsr);
            ++g_pieces.taken;
        }
    }
    // 2b. The same frame's picture right after its HUD draw (before the game's final pass).
    if (p.sl_res && p.hud_pic.res && g_fg.on) {
        if (!f.fg_hud_pic)
            f.fg_hud_pic = make_texture(f.w, f.h, view_format, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"HSF Reflex 2 FG picture with the HUD");
        if (f.fg_hud_pic) {
            const HudCopy box = hud_copy(p.hud_pic.res.Get(), p.hud_pic.extent);
            record_copy(L, p.hud_pic.res.Get(), p.hud_pic.state, f.fg_hud_pic.Get(), box.use_box ? &box.box : nullptr);
            s.held[6] = p.hud_pic.res;
            p.pair = true;
        }
    }

    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    const UINT gx = (p.w + 15) / 16, gy = (p.h + 15) / 16;

    // 3. The warp's depth: the game's depth turned into the warp's projection when the game's projection is
    //    known (Streamline camera constants), else the far plane everywhere (a turn around the camera itself
    //    does not depend on depth).
    if (p.fg_depth_cached) {
        record_copy(L, f.fg_depth.Get(), kNpsr, depth_target);
        p.depth_source = DepthSource::streamline;
        p.near_o = f.depth_near;
        p.far_o = f.depth_far;
    } else {
        ID3D12Resource* src = nullptr;
        DXGI_FORMAT src_format = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES src_state = kNpsr;
        uint32_t bx = 0, by = 0, ew = 0, eh = 0;
        const bool projection = g_settings.use_depth && p.cam_match && p.cam.depth_ok;
        if (projection && p.sl_depth.res) {
            const D3D12_RESOURCE_DESC dd = p.sl_depth.res->GetDesc();
            const DXGI_FORMAT sf = depth_srv_format(dd.Format);
            if (sf != DXGI_FORMAT_UNKNOWN && dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dd.SampleDesc.Count == 1) {
                src = p.sl_depth.res.Get();
                src_format = sf;
                src_state = p.sl_depth.state;
                by = p.sl_depth.extent[0];
                bx = p.sl_depth.extent[1];
                ew = p.sl_depth.extent[2];
                eh = p.sl_depth.extent[3];
                if (!ew || !eh || uint64_t(bx) + ew > dd.Width || uint64_t(by) + eh > dd.Height) {
                    bx = by = 0;
                    ew = uint32_t(dd.Width);
                    eh = dd.Height;
                }
                p.depth_source = DepthSource::streamline;
            }
        }
        if (!src && projection && p.depth_tex && p.depth_w && p.depth_h) {
            src = p.depth_tex.Get();
            src_format = kDepthCopyFormat;
            src_state = kNpsr;
            ew = p.depth_w;
            eh = p.depth_h;
            p.depth_source = DepthSource::dlss;
        }
        if (src) {
            write_srv(base + kConvSrv, src, src_format);
            write_uav(base + kConvUav, depth_target, kWarpDepthFormat);
            const bool probe = current_direct_camera(p) && p.cam.shot && !p.grouped_camera &&
                               g_settings.pivot_mode == 0 && character_protection(g_settings) && !first_person() &&
                               (p.depth_pivot || p.orbit < kThirdPersonPivot) && p.w >= kProbeColumns && p.h >= kProbeRows;
            write_uav_raw(base + kConvUav + 1, probe ? s.stats.Get() : nullptr, kStatsBytes);
            if (probe) {
                s.probe_qpc = p.cam.qpc;
                s.probe_shot = p.cam.shot;
                s.probe_near = p.near_o;
                s.probe_far = p.far_o;
                barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            struct {
                uint32_t w, h, bx, by, ew, eh;
                float lin_a, lin_b, near_o, far_o;
                uint32_t pad[2];
            } c{p.w, p.h, bx, by, ew, eh, p.cam.lin_a, p.cam.lin_b, p.near_o, p.far_o, {uint32_t(probe), 0}};
            const bool readable = (src_state & kNpsr) != 0;
            D3D12_RESOURCE_BARRIER b[2];
            UINT n = 0;
            if (!readable) b[n++] = transition(src, src_state, kNpsr);
            b[n++] = transition(depth_target, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->ResourceBarrier(n, b);
            L->SetPipelineState(g_dev.pso_depth_convert.Get());
            L->SetComputeRoot32BitConstants(0, 12, &c, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kConvSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kConvUav));
            L->Dispatch(gx, gy, 1);
            if (probe) {
                barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                L->CopyBufferRegion(s.readback.Get(), 4, s.stats.Get(), 4, kStatsBytes - 4);
            }
            n = 0;
            if (!readable) b[n++] = transition(src, kNpsr, src_state);
            b[n++] = transition(depth_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
            L->ResourceBarrier(n, b);
            if (p.depth_source == DepthSource::streamline) {
                s.held[2] = p.sl_depth.res;
                if (g_fg.on) {
                    if (!f.fg_depth) f.fg_depth = make_texture(p.w, p.h, kWarpDepthFormat, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                                              L"HSF Reflex 2 FG depth");
                    if (f.fg_depth) {
                        record_copy(L, depth_target, kNpsr, f.fg_depth.Get());
                        f.depth_near = p.near_o;
                        f.depth_far = p.far_o;
                        f.depth_ok = true;
                        f.character_ok = false;
                        f.depth_index = p.present_index;
                    }
                }
            } else
                s.held[3] = p.depth_tex;
        } else {
            p.depth_source = DepthSource::none;
            struct {
                uint32_t w, h;
                float value;
                uint32_t pad;
            } c{p.w, p.h, 1.0f, 0};
            L->SetPipelineState(g_dev.pso_fill.Get());
            L->SetComputeRoot32BitConstants(0, 4, &c, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kCovSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kFillUav));
            barrier(L, depth_target, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->Dispatch(gx, gy, 1);
            barrier(L, depth_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
        }
    }

    // 4. The game's own UI alpha, else the difference between the HUD-less picture and the group's last picture (the game's own frame).
    const bool native = p.sl_ui.res != nullptr;
    const bool recent_native = f.last_ui_ok && f.native_ui && uint32_t(p.present_index - f.mask_index) <= kFgReuse;
    const bool estimate = (!f.last_ui_ok || f.mask_index != p.present_index) && g_fg.cadence.original();
    p.hud_measured = p.hudless && (!g_fg.on || native || (p.hud_match == 2 && !recent_native && estimate));
    if (p.hud_measured) {
        if (g_fg.on) prepare_fg_mask(f, p.present_index, native);
        ID3D12Resource* dest = g_fg.on ? f.last_ui.Get() : ui_target;
        write_uav(base + kCovUav + 2, g_fg.on ? dest : nullptr, kFgLayerFormat);
        s.held[4] = p.sl_ui.res;
        if (s.probe_qpc) barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        L->CopyBufferRegion(s.stats.Get(), 0, g_dev.zeros.Get(), 0, sizeof(uint32_t));
        L->CopyBufferRegion(s.stats.Get(), kWideOffset, g_dev.zeros.Get(), 0, sizeof(uint32_t));
        D3D12_RESOURCE_BARRIER b[2] = {transition(s.stats.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                       transition(dest, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        L->ResourceBarrier(2, b);
        // See-through HUD: only where the colours are plain 0..1 numbers as blended (8-bit SDR); HDR keeps the solid mask.
        const DXGI_FORMAT shown = typed_format(f.format);
        // With the pair (2b) the mask is measured before the game's final pass: exact, but its colours are not the shown ones, so the HUD stays solid.
        const bool pair = g_fg.on && !native && p.pair;
        if (pair) {
            write_srv(base + kCovSrv + 0, f.fg_hud_pic.Get(), view_format);
            ++g_fg.pair_masks;
        }
        const bool see = g_fg.on && !native && !pair && g_settings.see_through_hud &&
                         (shown == DXGI_FORMAT_R8G8B8A8_UNORM || shown == DXGI_FORMAT_B8G8R8A8_UNORM);
        const uint32_t mode = native ? (p.alpha_only ? 3u : 2u) : g_fg.on ? (see ? 4u : 1u) : 0u;
        if (g_fg.on) f.last_see = see;
        struct {
            uint32_t w, h;
            float threshold;
            uint32_t radius, mode, strict, known, unused;
        } c{};
        // A HUD found by what stays on the screen is held in full. The check for a soft change of the whole picture (a mod after the copy) took its soft panels and
        // glows out again, more or fewer of them depending on the scene behind (2026-12-22, RE Village: about a quarter of the HUD).
        const bool known = g_fg.on && !native && !pair && p.hud_known;
        c.w = p.w;
        c.h = p.h;
        c.threshold = std::max(0.001f, known ? std::min(0.01f, g_settings.hud_threshold) : g_settings.hud_threshold);
        c.radius = uint32_t(std::clamp(g_settings.hud_dilate, 0, 4));
        c.mode = mode;
        c.strict = !pair && !known && g_settings.stand_out ? 1u : 0u;
        c.known = known ? 1u : 0u;
        L->SetPipelineState(g_dev.pso_coverage.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kCovSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kCovUav));
        L->Dispatch(gx, gy, 1);
        D3D12_RESOURCE_BARRIER a[2] = {transition(s.stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv)};
        L->ResourceBarrier(2, a);
        L->CopyBufferRegion(s.readback.Get(), 0, s.stats.Get(), 0, sizeof(uint32_t));
        L->CopyBufferRegion(s.readback.Get(), kWideOffset, s.stats.Get(), kWideOffset, sizeof(uint32_t));
        s.stats_pending = true;
        s.stats_pixels = p.w * p.h;
        s.stats_source = p.hud_source;
        s.stats_origin = f.color_origin;
        s.stats_native = native;
        s.stats_index = p.present_index;
        if (g_fg.on) {
            L->CopyBufferRegion(f.mask_count.Get(), f.mask_slot * sizeof(uint32_t), s.stats.Get(), 0, sizeof(uint32_t));
            L->CopyBufferRegion(f.mask_count.Get(), (2 + f.mask_slot) * sizeof(uint32_t), s.stats.Get(), kWideOffset, sizeof(uint32_t));
            barrier(L, f.mask_count.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            f.mask_index = p.present_index;
            f.last_ui_ok = true;
            f.native_ui = native;
            ++(native ? g_fg.masks : g_fg.differences);
        }
    }
    // A short group can miss its original. Bridge just that gap if the new
    // scene is an exact match. Do not extend the life of a reused mask.
    if (g_fg.on) {
        const bool own_mask = f.last_ui_ok && f.mask_index == p.present_index;
        if (p.hud_match == 2) {
            f.color_time = qpc_now();
            if (own_mask) f.mask_time = f.color_time;
        }
        const bool reuse_native = f.last_ui_ok && f.native_ui && uint32_t(p.present_index - f.mask_index) <= kFgReuse;
        const bool reuse_difference = p.generated && f.last_ui_ok && !f.native_ui &&
            (f.mask_index + 1 == p.present_index || (p.hud_match == 2 && uint32_t(p.present_index - f.mask_index) == kFgReuse));
        p.hud_used = p.hudless && (own_mask || reuse_native || reuse_difference);
    } else {
        p.hud_used = p.hud_measured && p.frame >= g_hud_untrusted_until;
    }

    // 5. Weapon mask from the DLSS depth.
    p.masked = g_settings.weapon_mask && p.depth_tex != nullptr;
    if (p.masked) {
        struct {
            uint32_t w, h, bx, by, ew, eh;
            float threshold;
            uint32_t inverted;
        } c{p.w, p.h, 0, 0, p.depth_w, p.depth_h, g_settings.weapon_depth, p.depth_inverted ? 1u : 0u};
        L->SetPipelineState(g_dev.pso_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        barrier(L, mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        L->Dispatch(gx, gy, 1);
        barrier(L, mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
        s.held[1] = p.depth_tex;
    }

    // 6. First-person cameras: what is nearer than the limit (the hands, the weapon) stays where it is, from the warp's
    //    own depth. (After chasmlol's reflex2-framewarp-reshade, MIT.)
    if (!p.masked && !g_settings.weapon_mask && g_settings.near_exclude > 0.0f && p.depth_source != DepthSource::none &&
        (first_person() || p.cam.near_still > 0.0f)) {
        write_srv(base + kMaskSrv + 0, depth_target, kWarpDepthFormat);
        struct {
            uint32_t w, h;
            float near_o, far_o, limit;
            uint32_t pad[3];
        } c{p.w, p.h, p.near_o, p.far_o, p.cam.near_still > 0.0f ? p.cam.near_still : g_settings.near_exclude, {0, 0, 0}};
        L->SetPipelineState(g_dev.pso_near_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        barrier(L, mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        L->Dispatch(gx, gy, 1);
        barrier(L, mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
        p.masked = true;
    }
    if (!p.masked) record_character_mask(p, depth_target, mask_target);
}

// The frame's camera model: the mouse position it was rendered with, how the game's camera turns, and the
// projection its depth texture was written with (record_common).
CamParams make_cam(const Prep& p, WarpStatus& st) {
    CamParams c;
    int64_t rx = 0, ry = 0, rq = 0;
    if (g_settings.use_markers && p.by_index && hooks::frame_ref(p.present_index, rx, ry, rq)) {
        st.reference_from_markers = true;
    } else {
        const uint64_t k = uint64_t(std::clamp(g_settings.presents_ago, 0, 8));
        const uint64_t i = p.frame >= k ? p.frame - k : 0;
        rx = g_hist_x[i % 32];
        ry = g_hist_y[i % 32];
        rq = g_hist_qpc[i % 32];
    }
    c.ref_start = rq;
    // HSF's flow camera: the picture shows the mouse the game's delay before the marker. Measure the newer mouse from there.
    if (g_settings.fg_newest_mouse && st.reference_from_markers && p.cam_match == 2 && p.cam.input_delay > 0 && rq > p.cam.input_delay) {
        int64_t dx, dy;
        if (camera::mouse_at(rq - p.cam.input_delay, dx, dy)) {
            rx = dx;
            ry = dy;
            c.ref_start = rq - p.cam.input_delay;
        }
    }
    c.ref_x = rx + camera::lead_at(rq - p.cam.input_delay);  // the counts the game drew it with: Draw ahead's loan included
    c.ref_y = ry;
    c.ref_qpc = rq;
    constexpr float d2r = 3.14159265358979f / 180.0f;
    // Degrees per count: measured from the game's camera unless set by hand (signed: see camera.h).
    float yaw = 0.0f, pitch = 0.0f;
    const char* source = "";
    camera::sensitivity(yaw, pitch, &source);
    c.yaw_per_count = yaw * d2r;
    c.pitch_per_count = pitch * d2r;
    st.sens_yaw = yaw;
    st.sens_pitch = pitch;
    std::snprintf(st.sens_source, sizeof(st.sens_source), "%s", source);
    c.max_angle = std::max(0.0f, g_settings.max_angle) * d2r;
    c.extra_yaw = g_settings.test_yaw * d2r;
    c.aspect = float(p.w) / float(std::max(1u, p.h));
    if (g_settings.auto_fov && p.cam_match && p.cam.vfov > 0.05f && p.cam.vfov < 3.0f) {
        c.vfov = p.cam.vfov;
    } else {
        const float fov = std::clamp(g_settings.fov, 10.0f, 170.0f) * d2r;
        c.vfov = g_settings.fov_horizontal ? 2.0f * std::atan(std::tan(fov * 0.5f) / c.aspect) : fov;
    }
    c.pitch0 = p.cam_match && p.cam.orientation_ok ? p.cam.view_pitch() : 0.0f;
    // Turning around a point in front of the camera moves near things differently from far ones: only
    // with the game's depth.
    c.orbit = p.depth_source != DepthSource::none ? p.orbit : 0.0f;
    c.character_mask = p.character_mask;
    c.depth_pivot = p.depth_pivot && c.character_mask;
    c.near_o = p.near_o;
    c.far_o = p.far_o;
    c.depth = p.depth_source != DepthSource::none;
    c.direct = p.cam.ngx || (!p.cam_match && hooks::g_info.ngx_camera_qpc.load() > hooks::g_info.constants_qpc.load());
    // A missed direct evaluation (e.g. a temporary switch from RR to SR) has no base pose.
    // Do not use a future/previous camera as this frame's or fall back to a large raw turn.
    if ((p.cam_match == 2 || current_direct_camera(p)) &&
        p.cam.orientation_ok && ms_since(p.cam.qpc) < (c.direct ? 100.0 : 250.0)) c.base = camera::pose_of(p.cam);
    if (g_fg.on && !c.direct && character_protection(g_settings) && p.orbit >= kThirdPersonPivot &&
        (!c.depth || (p.fg_depth_cached && p.depth_match != 2))) c.missing_subject_depth = true;
    if (c.direct) {
        if (g_fg.on && p.by_index && g_fg.cadence.size) c.base.present_step = g_fg.cadence.size;
        const auto& probe = g_frame.depth_pivot;
        const bool automatic = g_settings.pivot_mode == 0 && character_protection(g_settings) && !first_person();
        c.missing_subject_depth = automatic && !c.depth && probe.get(p.cam) >= kThirdPersonPivot;
        g_frame.protection.record(p.cam.shot, automatic,
                                  c.depth, c.character_mask, c.depth_pivot && probe.confirmed < probe.last);
        static int64_t last_log = 0;
        if (ms_since(last_log) >= 5000.0) {
            last_log = qpc_now();
            int samples = 0;
            camera::pivot_estimate(&samples);
            logf(Log::info, "direct DLSS: present %llu, camera %s, age %.1f ms, vertical FOV %.1f, depth %ux%u, near %.5f, pivot %.3f (%d samples), character mask %d, depth pivot %d",
                 (unsigned long long)p.frame, c.base.ok ? "current" : "unmatched", p.cam.qpc ? ms_since(p.cam.qpc) : -1.0,
                 c.vfov / d2r, c.depth ? p.depth_w : 0, c.depth ? p.depth_h : 0, c.base.scale, c.orbit, samples, int(c.character_mask), int(c.depth_pivot));
            g_frame.protection.report();
        }
    }
    st.vfov_deg = c.vfov / d2r;
    st.pitch_deg = c.pitch0 / d2r;
    st.aspect = c.aspect;
    st.pivot = c.orbit;
    st.depth_pivot = c.depth_pivot;
    st.depth_source = p.depth_source;
    st.hud_match = p.hud_match;
    if (g_fg.on && p.hud_used) {
        st.fg_native_ui = g_frame.native_ui;
        st.fg_reused_ui = g_frame.mask_index != p.present_index;
    }
    st.hud_stale = p.sl_stale;
    st.depth_match = p.depth_match;
    st.camera_match = p.cam_match;
    st.direct_camera = c.direct;
    st.direct_matched = c.direct && c.base.ok;
    st.character_mask = p.character_mask;
    st.character_motion = p.character_motion;
    return c;
}

// The camera model of a picture DLSS Frame Generation made: part of the way (t) from the game's frame before to its own.
CamParams lerp_cam(const CamParams& a, const CamParams& b, float t) {
    CamParams c = b;
    const auto mix = [t](int64_t x, int64_t y) { return x + int64_t(double(y - x) * double(t)); };
    c.ref_x = mix(a.ref_x, b.ref_x);
    c.ref_y = mix(a.ref_y, b.ref_y);
    if (a.ref_qpc && b.ref_qpc) c.ref_qpc = mix(a.ref_qpc, b.ref_qpc);
    if (a.ref_start && b.ref_start) c.ref_start = mix(a.ref_start, b.ref_start);
    c.pitch0 = a.pitch0 + (b.pitch0 - a.pitch0) * t;
    if (a.base.ok && b.base.ok)
        c.base = camera::lerp_pose(a.base, b.base, t, c.orbit);
    else
        c.base.ok = false;
    return c;
}

// Save the unmodified camera even when the final picture of a group never arrives.
void fg_camera(const Prep& p, CamParams& c) {
    c.grouped = g_fg.on;
    if (!g_fg.on || !p.by_index) return;
    if ((p.depth_match == 2 || p.own_copy) && c.depth) ++g_fg.paired_depth;
    if (c.character_mask) ++g_fg.protected_pictures;
    if (!g_fg.current_ok || (!g_fg.current.base.ok && c.base.ok)) {
        g_fg.current = c;
        g_fg.current_ok = true;
        // Capture can pause while the game continues reporting cameras. Recover
        // only the immediately preceding token, never the latest unrelated pose.
        if ((!g_fg.prev_ok || !g_fg.prev.base.ok) && !c.direct && c.base.ok && p.cam_match == 2 &&
            g_settings.follow_game_camera && p.cam.has_index && p.cam.index == p.present_index) {
            camera::FrameCam old;
            if (camera::find(true, p.present_index - 1, old) == 2 && !old.ngx && old.qpc < p.cam.qpc &&
                p.cam.qpc - old.qpc <= qpc_freq() / 10 && std::fabs(old.vfov - p.cam.vfov) < 0.2f) {
                const auto pose = camera::pose_of(old);
                if (camera::continuous(pose, c.base, c.orbit) && c.base.t - pose.t <= qpc_freq() / 10) {
                    g_fg.prev = {};
                    g_fg.prev.base = pose;
                    g_fg.prev.pitch0 = old.view_pitch();
                    g_fg.prev.vfov = c.vfov;
                    if (g_settings.use_markers)
                        hooks::frame_ref(old.index, g_fg.prev.ref_x, g_fg.prev.ref_y, g_fg.prev.ref_qpc);
                    g_fg.prev_ok = true;
                    ++g_fg.recovered;
                }
            }
        }
    }
    if (p.generated) {
        if (g_fg.prev_ok)
            c = lerp_cam(g_fg.prev, c, p.fg_t);
        else
            ++g_fg.unmatched;
    }
}

// A generated picture was drawn between the two game cameras. Advance it by at most one
// picture interval, including the original at the end of the group. An unstable group gets
// no warp until it has a reliable reference again. Still cache its depth, HUD and camera.
bool game_target(const Prep& p, const CamParams& c, GameTarget& target, Miss& why) {
    target = {};
    why = Miss::none;
    const auto miss = [&why](Miss m) {
        why = m;
        return false;
    };
    target.follow = g_settings.follow_game_camera && c.base.ok;
    target.move = target.follow && movement_warped() && p.depth_source != DepthSource::none &&
                  !(p.fg_depth_cached && p.depth_match != 2) && c.base.pos_ok && c.base.scale > 0.0f;
    if (!g_fg.on) return true;
    const auto& cadence = g_fg.cadence;
    if (!p.by_index) return miss(Miss::no_marker);
    if (cadence.size < 2) return miss(Miss::group_size);
    // One more than expected: the game's marker came a picture late or the count has just changed. It gets the turn of the group's last picture.
    if (cadence.place > cadence.size) return miss(Miss::extra_picture);
    if (!g_fg.prev_ok) return miss(Miss::no_previous);
    if (!g_fg.current_ok) return miss(Miss::no_current);
    if (c.missing_subject_depth) return miss(Miss::character_depth);
    const auto& a = g_fg.prev;
    const auto& b = g_fg.current;
    if (g_settings.follow_game_camera && (!a.base.ok || !b.base.ok || !c.base.ok) &&
        (a.base.ok || b.base.ok || c.direct || p.cam.has_index))
        return miss(!a.base.ok ? Miss::camera_previous : !b.base.ok ? Miss::camera_current : Miss::camera_picture);
    if (a.base.ok && b.base.ok && (!camera::continuous(a.base, b.base, b.orbit) ||
        std::fabs(a.vfov - b.vfov) > 0.2f)) return miss(Miss::cut);
    const int64_t before = target.follow ? a.base.t : a.ref_qpc;
    const int64_t after = target.follow ? b.base.t : b.ref_qpc;
    const int64_t span = after - before;
    if (before <= 0 || span <= 0) return miss(Miss::time_zero);
    if (span > qpc_freq() / 10) return miss(Miss::time_long);
    target.lead = std::min(span / cadence.size, qpc_freq() / 60);
    if (target.lead <= 0) return miss(Miss::time_zero);
    // The real frame of this group, when its mouse reference was read at its own camera's input time (Reflex2Warp v0.7.4, MIT).
    const auto& real = p.generated ? b : c;
    if (target.follow && !c.direct && real.base.ok && real.ref_qpc && real.ref_qpc == real.base.t) {
        target.real.x = real.ref_x;
        target.real.y = real.ref_y;
        target.real.qpc = real.ref_qpc;
        target.real.start = real.ref_start ? real.ref_start : real.ref_qpc;
        if (p.generated) {
            const camera::Shift d = camera::step_between(c.base, b.base);
            if (!d.ok) target.real.qpc = 0;
            target.real.yaw = d.yaw;
            target.real.pitch = d.pitch;
        }
    }
    return true;
}

// A stretch of pictures without a turn is a jump back and a jump forward of the camera. Told when it ends, with what its first picture looked like.
void track_misses(const Prep& p, const CamParams& c, Miss why) {
    static struct Run { uint64_t pictures = 0; int64_t start = 0; Miss first = Miss::none; char detail[480] = ""; } run;
    static int64_t second = 0;
    static int told = 0;
    if (why != Miss::none) {
        ++g_fg.untimed;
        ++g_fg.misses[size_t(why)];
        if (!run.pictures++) {
            ++g_fg.runs;
            run.start = qpc_now();
            run.first = why;
            const auto& a = g_fg.prev.base;
            const auto& b = g_fg.current.base;
            std::snprintf(run.detail, sizeof(run.detail), "frame %u, number moved by %u, picture %u of %u, cameras before/now/picture %d/%d/%d, %.1f ms apart, camera match %d, depth %d match %d cached %d",
                          p.present_index, g_fg.step, g_fg.cadence.place + 1, g_fg.cadence.size, int(g_fg.prev_ok && a.ok), int(g_fg.current_ok && b.ok), int(c.base.ok),
                          a.ok && b.ok ? qpc_ms(b.t - a.t) : 0.0, int(p.cam_match), int(c.depth), int(p.depth_match), int(p.fg_depth_cached));
            if (why == Miss::cut) {
                constexpr float d2r = 3.14159265f / 180.0f;
                // What camera::continuous() and the zoom test looked at.
                const auto angle = [](const float u[3], const float v[3]) { return std::acos(std::clamp(u[0] * v[0] + u[1] * v[1] + u[2] * v[2], -1.0f, 1.0f)) / d2r; };
                float moved = 0.0f, left = 0.0f;
                const float orbit = g_fg.current.orbit;
                for (int i = 0; i < 3; ++i) {
                    const float d = b.pos[i] - a.pos[i], e = d + orbit * (b.fwd[i] - a.fwd[i]);
                    moved += d * d;
                    left += e * e;
                }
                const size_t used = std::strlen(run.detail);
                std::snprintf(run.detail + used, sizeof(run.detail) - used, "; turned %.1f deg, sideways %.1f deg (most 23.1, 60 when the camera moved with the turn), camera moved %.2f, %.2f of it not from the turn (most %.2f), zoom %.1f deg (most %.1f)",
                              angle(a.fwd, b.fwd), angle(a.right, b.right), std::sqrt(moved), std::sqrt(left), b.scale > 0.0f ? std::max(50.0f * b.scale, 0.25f * orbit) : 0.0f,
                              (g_fg.current.vfov - g_fg.prev.vfov) / d2r, 0.2f / d2r);
            }
        }
        return;
    }
    if (!run.pictures) return;
    if (ms_since(second) >= 1000.0) {
        second = qpc_now();
        told = 0;
    }
    if (told++ < 5)  // a second at most: the 10 second line has them all
        logf(Log::info, "FG pictures without a turn: %llu in a row, %.0f ms, first because: %s (%s)", (unsigned long long)run.pictures, ms_since(run.start), miss_name(run.first), run.detail);
    run = {};
}


// The blit's root parameters: its constants, the warp's matrix buffer (the edge smear works out where the warp made
// pixels up with it) and its textures.
// For composition, the GPU checks each difference mask against the coverage limit.
void set_blit_params(ID3D12GraphicsCommandList* L, uint32_t view, uint32_t convert, uint32_t w, uint32_t h, ID3D12Resource* matrix,
                     D3D12_GPU_DESCRIPTOR_HANDLE table, bool hud_limit = true, uint32_t mask_slot = 0, bool previous = false,
                     bool protect_repeats = false, uint32_t more_flags = 0) {
    struct {
        uint32_t view, convert;
        float w, h, strength;
        uint32_t max_hud_pixels, slot, mask_flags;
    } c{view, convert, float(w), float(h), std::clamp(g_settings.edge_blur, 0.0f, 2.0f),
        hud_limit ? uint32_t(w * h * std::clamp(g_settings.hud_max_coverage, 0.0f, 1.0f)) : 0xFFFFFFFFu, mask_slot,
        uint32_t(previous) | (protect_repeats ? 2u : 0u) | more_flags};
    L->SetGraphicsRoot32BitConstants(0, 8, &c, 0);
    L->SetGraphicsRootConstantBufferView(1, matrix->GetGPUVirtualAddress());
    L->SetGraphicsRootDescriptorTable(2, table);
}

// Extract each picture's UI and replace only the covered pixels with the cached scene.
// (Based on chasmlol's reflex2-framewarp-reshade, MIT.)
bool record_compose(Prep& p, ID3D12Resource* color_target, ID3D12Resource* ui_target, D3D12_RESOURCE_STATES color_rest) {
    Frame& f = g_frame;
    if (!p.hud_used || !color_target || !ui_target || !p.hudless || !f.last_ui || !f.mask_count) return false;
    if (!(color_target->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        !(ui_target->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return false;
    const DXGI_FORMAT typed = typed_format(f.format);
    if (g_dev.compose_format != typed) {
        g_dev.pso_compose = make_compose_pso(typed);
        g_dev.compose_format = typed;
    }
    if (!g_dev.pso_compose) return false;
    ID3D12GraphicsCommandList* L = p.L;
    const UINT table = p.base + kComposeSrv;
    write_srv(table, f.bb_copy.Get(), typed);
    write_srv(table + 1, p.hudless, typed);
    write_srv(table + 2, f.last_ui.Get(), kFgLayerFormat);
    D3D12_SHADER_RESOURCE_VIEW_DESC count{};
    count.Format = DXGI_FORMAT_R32_UINT;
    count.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    count.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    count.Buffer.NumElements = 4;
    g_dev.dev->CreateShaderResourceView(f.mask_count.Get(), &count, cpu_at(table + 3));
    // Check continuity when accepting a group. Do not age out its fallback
    // halfway through the same uninterrupted sequence of generated pictures.
    const bool previous = f.previous_ok && p.hud_match == 2 && uint32_t(p.present_index - f.previous_index) <= kFgReuse;
    write_srv(table + 4, previous ? f.previous_ui.Get() : nullptr, kFgLayerFormat);
    const UINT r0 = UINT(kSlots) + UINT(p.slot_index) * 2;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv[2] = {rtv_at(r0), rtv_at(r0 + 1)};
    D3D12_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rd.Format = typed;
    g_dev.dev->CreateRenderTargetView(color_target, &rd, rtv[0]);
    rd.Format = kWarpFormat;
    g_dev.dev->CreateRenderTargetView(ui_target, &rd, rtv[1]);
    {
        D3D12_RESOURCE_BARRIER b[] = {transition(color_target, color_rest, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(ui_target, kAllSrv, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(f.bb_copy.Get(), kNpsr, kAllSrv), transition(p.hudless, kNpsr, kAllSrv)};
        L->ResourceBarrier(4, b);
    }
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
    L->SetPipelineState(g_dev.pso_compose.Get());
    L->OMSetRenderTargets(2, rtv, FALSE, nullptr);
    const D3D12_VIEWPORT vp{0.0f, 0.0f, float(p.w), float(p.h), 0.0f, 1.0f};
    const D3D12_RECT sc{0, 0, LONG(p.w), LONG(p.h)};
    L->RSSetViewports(1, &vp);
    L->RSSetScissorRects(1, &sc);
    L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // The game's own UI alpha marks its UI, however much of the screen that is (a menu opening: it stays in place
    // until the menu check pauses Frame Warp). A difference mask that large compared the wrong pictures.
    uint32_t see = (f.last_see ? 4u : 0u) | (previous && f.previous_see ? 8u : 0u);
    // HUD safety net: the difference masks of the last moments were soft over much of the screen (and not from the pair, whose count is 0).
    const bool soft = g_settings.hud_safety_net && !f.native_ui && qpc_now() < g_soft_until;
    if (g_settings.hud_safety_net && !f.native_ui) see |= 64u;  // the GPU check of this mask's own soft count
    if (soft) see |= 16u;
    if (g_settings.hud_hold && previous) see |= 32u;
    set_blit_params(L, 0, 0, p.w, p.h, p.slot->matrix.Get(), gpu_at(table), !f.native_ui, f.mask_slot, previous, false, see);
    if (f.last_see && !soft) ++g_fg.see_through;
    if (soft) ++g_fg.soft_composed;
    L->DrawInstanced(3, 1, 0, 0);
    {
        D3D12_RESOURCE_BARRIER a[] = {transition(color_target, D3D12_RESOURCE_STATE_RENDER_TARGET, color_rest),
                                      transition(ui_target, D3D12_RESOURCE_STATE_RENDER_TARGET, kAllSrv),
                                      transition(f.bb_copy.Get(), kAllSrv, kNpsr), transition(p.hudless, kAllSrv, kNpsr)};
        L->ResourceBarrier(4, a);
    }
    ++g_fg.composed;
    if (f.mask_index != p.present_index) ++g_fg.reused;
    return true;
}

// The game frame of this group as the drawn picture's camera sees it: its clip space to the drawn picture's, and back. False when it cannot be told.
bool carry_matrices(const Prep& p, const CamParams& drawn, float out[32]) {
    const auto& own = g_fg.current;
    if (!g_fg.on || !g_fg.current_ok || !own.base.ok || !drawn.base.ok || own.direct || drawn.direct || !drawn.depth) return false;
    if (!(p.depth_source == DepthSource::streamline ? p.depth_match == 2 : p.depth_source == DepthSource::dlss && p.own_copy)) return false;
    const camera::Shift d = camera::step_between(drawn.base, own.base);
    if (!d.ok) return false;
    CamParams c = drawn;
    c.extra_yaw = 0.0f;
    View v;
    v.yaw = d.yaw;
    v.pitch = d.pitch;
    if (d.moved) std::memcpy(v.eye, d.eye, sizeof(v.eye));
    else add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    build_matrix(out, c, v);
    return finite_matrix(*reinterpret_cast<float (*)[32]>(out));
}

void dispatch_carry(Prep& p, uint32_t stage, const float* m) {
    struct {
        uint32_t w, h, stage;
        float near_far, m[16];
    } c{p.w, p.h, stage, p.near_o / p.far_o, {}};
    std::memcpy(c.m, m, sizeof(c.m));
    ID3D12GraphicsCommandList* L = p.L;
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    L->SetPipelineState(g_dev.pso_carry.Get());
    L->SetComputeRoot32BitConstants(0, 20, &c, 0);
    L->SetComputeRootDescriptorTable(1, gpu_at(p.base + (stage == 3 ? kPatchSrv : kCarrySrv)));
    L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kCarryUav));
    L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
    D3D12_RESOURCE_BARRIER all{};
    all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    L->ResourceBarrier(1, &all);
}

// Before the warp: its depth where this picture has things, and what the shown view needs of the game frame (see kCarry).
bool record_carry(Prep& p, const float* m) {
    Frame& f = g_frame;
    if (!f.shown_map) f.shown_map = make_texture(p.w, p.h, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"HSF Reflex 2 shown map");
    if (!f.drawn_map) f.drawn_map = make_texture(p.w, p.h, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"HSF Reflex 2 drawn map");
    if (!f.shown_map || !f.drawn_map) return false;
    for (const UINT at : {p.base + UINT(kCarrySrv), p.base + UINT(kPatchSrv)}) {
        write_srv(at, f.depth.Get(), kWarpDepthFormat);
        write_srv(at + 2, p.masked ? f.mask.Get() : nullptr, kMaskFormat);
        write_srv_raw(at + 3, p.slot->matrix.Get(), 128);
    }
    write_srv(p.base + kCarrySrv + 1, p.hud_used ? f.ui.Get() : nullptr, kWarpFormat);
    write_srv(p.base + kPatchSrv + 1, p.hudless, typed_format(f.format));
    write_uav(p.base + kCarryUav, f.shown_map.Get(), DXGI_FORMAT_R32_UINT);
    write_uav(p.base + kCarryUav + 1, f.drawn_map.Get(), DXGI_FORMAT_R32_UINT);
    write_uav(p.base + kCarryUav + 2, f.depth.Get(), kWarpDepthFormat);
    write_uav(p.base + kCarryUav + 3, f.out.Get(), kWarpFormat);
    dispatch_carry(p, 0, m);
    dispatch_carry(p, 1, m);
    if (p.fg_t < 1.0f) {
        barrier(p.L, f.depth.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch_carry(p, 2, m);
        barrier(p.L, f.depth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
    }
    return true;
}

// HSF's own warp in place of NVIDIA's (kBend), into `in.out`. False: not possible, NVIDIA's goes on.
bool record_bend(Prep& p, const WarpInputs& in) {
    if (!g_settings.bend || !g_dev.pso_bend || !in.hudless || !in.depth || !in.matrix) return false;
    const uint32_t cw = (in.w + 3) / 4, ch = (in.h + 3) / 4;
    const UINT bytes = cw * ch * 20;
    if (g_dev.bend_w != cw || g_dev.bend_h != ch || !g_dev.bend_matrix) {
        for (auto& c : g_dev.bend_cells) {
            if (c) bury(std::move(c));
            c = make_buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, L"HSF Reflex 2 bend cells");
        }
        if (!g_dev.bend_matrix)
            g_dev.bend_matrix = make_buffer(128, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, L"HSF Reflex 2 bend cameras");
        g_dev.bend_w = cw;
        g_dev.bend_h = ch;
    }
    if (!g_dev.bend_cells[0] || !g_dev.bend_cells[1] || !g_dev.bend_matrix) return false;
    ID3D12GraphicsCommandList* L = p.L;
    const auto view = [](ID3D12Resource* r) { return typed_format(r->GetDesc().Format); };
    write_srv(p.base + kBendSrv + 0, in.hudless, view(in.hudless));
    write_srv(p.base + kBendSrv + 1, in.ui, in.ui ? view(in.ui) : kWarpFormat);
    write_srv(p.base + kBendSrv + 2, in.depth, kWarpDepthFormat);
    write_srv(p.base + kBendSrv + 3, in.mask, kMaskFormat);
    for (UINT k = 0; k < 2; ++k) {
        const UINT at = p.base + kBendUav + 4 * k;
        write_uav(at, in.out, kWarpFormat);
        write_uav_raw(at + 1, g_dev.bend_cells[k].Get(), bytes);
        write_uav_raw(at + 2, g_dev.bend_cells[k ^ 1].Get(), bytes);
        write_uav_raw(at + 3, g_dev.bend_matrix.Get(), 128);
    }
    // The latch thread rewrites the matrices until the GPU gets here: one copy, so that every pass turns by the same angle.
    barrier(L, g_dev.bend_matrix.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyBufferRegion(g_dev.bend_matrix.Get(), 0, in.matrix, 0, 128);
    barrier(L, g_dev.bend_matrix.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    L->SetPipelineState(g_dev.pso_bend.Get());
    L->SetComputeRootDescriptorTable(1, gpu_at(p.base + kBendSrv));
    UINT table = 0;
    const auto pass = [&](uint32_t stage, uint32_t step) {
        struct {
            uint32_t w, h, cw, ch, stage, step;
            float stretch;
            uint32_t has_ui;
        } c{in.w, in.h, cw, ch, stage, step, 0.5f, in.ui ? 1u : 0u};
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kBendUav + 4 * table));
        const uint32_t w = stage == 3 ? in.w : cw, h = stage == 3 ? in.h : ch;
        L->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER all{};
        all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        L->ResourceBarrier(1, &all);
        table ^= 1;
    };
    pass(0, 0);
    for (const uint32_t step : shaders::kBendSteps) pass(1, step);
    pass(2, 0);
    pass(3, 0);
    barrier(L, g_dev.bend_matrix.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

// Warp in the game's frames: the frame is warped once and written back into the game's back buffer.
// `queue`: ReShade's queue, whose own commands go first; nullptr on DXGI's swap chain under Streamline, where ReShade has none. `native_queue`: the queue that presents.
void warp_in_band(reshade::api::command_queue* queue, ID3D12CommandQueue* native_queue, ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    struct Own {
        Own() { t_own_commands = true; }
        ~Own() { t_own_commands = false; }
    } own_commands;
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    const uint32_t w = uint32_t(bbd.Width), h = bbd.Height;
    st.width = w;
    st.height = h;
    if (!ensure_frame(w, h, bbd.Format) || !ensure_inband_textures() || !ensure_blit_pso(bbd.Format)) {
        std::snprintf(st.state, sizeof(st.state), "could not create the frame textures (see HSF.log)");
        return;
    }
    ensure_paste_pso(bbd.Format);  // the overlay layer only: the warp goes on without it
    const int64_t t0 = qpc_now();
    Prep p;
    p.frame = frame;
    p.bb = bb;
    p.w = w;
    p.h = h;
    if (!begin_frame(p, st)) return;
    Slot& s = *p.slot;
    ID3D12GraphicsCommandList* L = p.L;
    if (!ensure_latewarp(L, w, h, &wait_idle)) {
        L->Close();
        std::snprintf(st.state, sizeof(st.state), "Frame Warp is not available: %s", g_lw.status);
        return;
    }
    Frame& f = g_frame;
    record_common(p, f.ui.Get(), f.mask.Get(), f.depth.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    CamParams cam = make_cam(p, st);
    fg_camera(p, cam);
    GameTarget target;
    Miss why = Miss::none;
    const bool timed = game_target(p, cam, target, why);
    if (g_fg.on) check_guesses();
    {
        static int64_t logged = 0;
        if (ms_since(logged) >= 10000.0) {
            logged = qpc_now();
            log_hud_score();
        }
    }
    track_misses(p, cam, why);
    st.movement_warped = timed && target.move;
    const bool composed = g_fg.on && record_compose(p, f.gen.Get(), f.ui.Get(), kNpsr);
    if (g_fg.on && !composed) p.hud_used = false;
    if (g_fg.on && g_settings.hud_enable && !p.hud_used) ++g_fg.bare;
    write_srv(p.base + kBlitSrv + 0, f.out.Get(), kWarpFormat);
    write_srv(p.base + kBlitSrv + 1, p.hud_used ? f.ui.Get() : nullptr, p.hud_used ? kWarpFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
    write_srv(p.base + kBlitSrv + 2, p.masked ? f.mask.Get() : nullptr, kMaskFormat);

    // Frame Warp.
    WarpInputs in;
    in.out = f.out.Get();
    in.hudless = composed ? f.gen.Get() : p.hud_used ? p.hudless : f.bb_copy.Get();
    // HSF's and ReShade's menus are in the picture too (drawn into the real frame before frame generation): taken out here, laid over still after the warp.
    if (g_fg.on && g_settings.debug_view == 0) in.hudless = scrub_overlay(L, s, UINT(p.slot_index), in.hudless, kNpsr, w, h);
    in.ui = p.hud_used ? f.ui.Get() : nullptr;
    in.depth = f.depth.Get();
    in.mask = p.masked ? f.mask.Get() : nullptr;
    in.matrix = s.matrix.Get();
    in.w = w;
    in.h = h;
    const bool menu_ui = frame < g_big_ui_until;  // a menu or another large UI: the frame as the game drew it
    const bool braked = g_settings.warp_brake && qpc_now() < g_brake_until;  // too many failed warps just now
    const bool cam_bad = camera_check_failing();  // Reflex2CameraCheck=2 and the camera HSF reads disagrees with the game's
    const bool big_ui = menu_ui || braked || cam_bad;
    if (g_fg.on && menu_ui) ++g_fg.big_ui;
    View submitted;
    const bool bend = g_settings.bend && g_dev.pso_bend;  // HSF's own warp: always with late updates
    if (!big_ui && timed && !bend) {
        const int64_t now = qpc_now();
        in.route = select_route(cam, h, frame, now, game_aim_elapsed(cam, target, now), [&] {
            int64_t x, y;
            g_input.read(x, y);
            submitted = game_view(now, cam, target, x, y);
            return submitted;
        });
    }
    float own[32];
    const bool carried = !big_ui && timed && carry_matrices(p, cam, own) && record_carry(p, own);
    if (carried) ++g_fg.carried;
    const bool bent = bend && !big_ui && timed && record_bend(p, in);
    const bool warped = bent || (!big_ui && timed && evaluate_latewarp(L, in));
    if (!big_ui && timed) {
        g_fail_bits = (g_fail_bits << 1) | (warped ? 0u : 1u);
        if (g_settings.warp_brake && std::popcount(g_fail_bits) >= 6) {
            g_brake_until = qpc_now() + qpc_freq();
            g_fail_bits = 0;
            if (g_brakes++ % 20 == 0)
                logf(Log::warning, "Frame Warp failed 6 times in 32 pictures (%s): paused for 1 second (%llu such pauses)", g_lw.status,
                     (unsigned long long)g_brakes);
        }
    }
    // Only when the game frame's picture without the HUD is here.
    if (carried && warped && !bent && p.hudless && p.hud_match == 2) {
        D3D12_RESOURCE_BARRIER done{};
        done.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        L->ResourceBarrier(1, &done);
        dispatch_carry(p, 3, own + 16);
        ++g_fg.filled;
    }
    const bool clean = warped && in.route == WarpRoute::clean;

    // The warped picture into the back buffer.
    if (warped) {
        ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
        L->SetDescriptorHeaps(1, heaps);  // NGX replaced them
        L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
        L->SetPipelineState(g_dev.pso_blit.Get());
        barrier(L, f.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(UINT(p.slot_index));
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = f.format;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_dev.dev->CreateRenderTargetView(bb, &rd, rtv);
        L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
        L->RSSetViewports(1, &vp);
        L->RSSetScissorRects(1, &sc);
        L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        uint32_t view = uint32_t(g_settings.debug_view);
        if ((view == 1 && !p.hud_used) || (view == 2 && !p.masked)) view = 0;
        set_blit_params(L, view, 0, w, h, s.matrix.Get(), gpu_at(p.base + kBlitSrv));
        L->DrawInstanced(3, 1, 0, 0);
        if (view == 0) paste_overlay(L, s, w, h, bbd.Format);
        barrier(L, f.out.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (t_bb_state != D3D12_RESOURCE_STATE_RENDER_TARGET) barrier(L, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, t_bb_state);
    if (FAILED(L->Close())) {
        s.stats_pending = false;
        s.probe_qpc = 0;
        std::snprintf(st.state, sizeof(st.state), "could not close the command list");
        return;
    }

    // Submit on the present queue, after anything ReShade still has queued. (The blit's edge smear reads the slot's
    // matrix buffer: after a clean pass it holds that pass's view and stays as it is.)
    if (clean) {
        store_matrix(s.matrix_ptr, g_lw.fixed.matrix);
    } else if (warped) {
        int64_t x, y;
        g_input.read(x, y);
        submitted = game_view(qpc_now(), cam, target, x, y);
        write_matrix_view(s.matrix_ptr, cam, submitted);
    }
    if (queue) queue->flush_immediate_command_list();
    ID3D12CommandList* lists[] = {s.exec};
    native_queue->ExecuteCommandLists(1, lists);
    if (warped) g_lw.routes.submitted(in.route, frame, qpc_now());
    const uint64_t value = ++g_dev.fence_next;
    native_queue->Signal(g_dev.fence.Get(), value);
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        s.cam = cam;
        s.target = target;
        s.fence_value = value;
        s.active = warped && !clean;
        s.guess = submitted.guess;
        s.turned = warped && target.lead > 0;
        if (s.turned && s.guess.on) ++g_guess.sent;
        s.latched_qpc = qpc_now();
        s.last_view = submitted;
        s.trace_frame = frame;
        s.trace_generated = p.generated;
        s.trace_fg_t = p.fg_t;
        s.trace_live = s.active;
        s.trace_submit = s.latched_qpc;
        s.input_qpc = cam.ref_qpc;
    }
    if (g_settings.draw_ahead && warped) {
        // Only while the mouse turns the camera at a known rate, and the game does not smooth it: a loan the camera reaches bit by bit could not be told from a turn.
        const camera::Sensitivity m = camera::measured();
        const camera::Answered a = camera::answered();
        const bool known = m.yaw_ok && !flowcam::Learning() && camera::follows_mouse() == 1 && !a.stick && a.ok[0] && std::fabs(a.carry[0]) < 0.25f;
        const int64_t cover = target.lead > 0 ? target.lead : qpc_now() - cam.ref_qpc;
        draw_ahead::Warped(std::fabs(cam.yaw_per_count), cover, known && cam.ref_qpc > 0);
    }
    g_input_age.roll();

    st.record_ms = qpc_ms(qpc_now() - t0);
    st.warping = warped;
    st.hud_source = p.hud_used ? p.hud_source : HudSource::none;
    if (warped) {
        ++g_frames_warped;
        if (p.hud_used)
            std::snprintf(st.state, sizeof(st.state), "warping, HUD kept in place (%s)", hud_source_name(p.hud_source));
        else if (p.hud_measured)
            std::snprintf(st.state, sizeof(st.state), "warping everything: the HUD-less picture covered too much of the screen");
        else
            std::snprintf(st.state, sizeof(st.state), "warping everything (no HUD-less picture this frame)");
        if (g_input_age.game_ms > 0.0f) {
            const size_t used = std::strlen(st.state);
            std::snprintf(st.state + used, sizeof(st.state) - used, "; turns %.1f ms sooner (input %.1f ms old, game's own %.1f ms)",
                          g_input_age.game_ms - g_input_age.warp_ms, g_input_age.warp_ms, g_input_age.game_ms);
        }
    } else if (cam_bad && !menu_ui) {
        std::snprintf(st.state, sizeof(st.state), "paused: the camera HSF reads disagrees with the game's own (camera check)");
    } else if (braked && !menu_ui) {
        std::snprintf(st.state, sizeof(st.state), "paused for a second: Frame Warp failed too often (%s)", g_lw.status);
    } else if (big_ui) {
        std::snprintf(st.state, sizeof(st.state), "paused: a menu or another large UI covers %.0f%% of the screen", g_last_coverage * 100.0f);
    } else if (!timed) {
        std::snprintf(st.state, sizeof(st.state), "unwarped picture while waiting for matching frame generation timing");
    } else {
        std::snprintf(st.state, sizeof(st.state), "Frame Warp failed: %s", g_lw.status);
    }
}

// ReShade.log notes when the game's camera stops or starts turning with the mouse, and the pivot estimate.
void log_camera_changes() {
    static int last_follow = -2;
    static int64_t last_follow_log = 0;
    const int follow = camera::follows_mouse();
    if (follow != last_follow) {
        if (last_follow != -2 && ms_since(last_follow_log) > 2000.0) {
            logf(Log::info, "game camera: %s (%s)",
                 follow == 1 ? "turns with the mouse or gamepad" : follow == 0 ? "not turned by player input (menu or cutscene), Frame Warp pauses" : "no camera data", camera::follow_reason());
            last_follow_log = qpc_now();
        }
        last_follow = follow;
    }
    static float last_pivot = -1.0f;
    static int64_t last_pivot_log = 0;
    int samples = 0;
    const float pivot = camera::pivot_estimate(&samples);
    if (samples >= 5 && ms_since(last_pivot_log) > 10000.0 && std::fabs(pivot - last_pivot) > 0.15f * std::max(0.05f, last_pivot)) {
        logf(Log::info, "camera pivot estimate: %.3f units in front of the camera (%d turns measured)", pivot, samples);
        last_pivot = pivot;
        last_pivot_log = qpc_now();
    }
}

}  // namespace

// ----------------------------------------------------------------------------------------------------
// Warp
// ----------------------------------------------------------------------------------------------------

thread_local bool t_own_commands = false;

uint64_t Warp::present_count() const { return g_presents.load(std::memory_order_relaxed); }

WarpStatus Warp::status() const {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    return g_status;
}

void Warp::on_destroy_swapchain(reshade::api::swapchain*) {
    // Our lists that use the back buffers must finish before the game resizes or releases them.
    if (g_dev.ready.load()) wait_idle();
}

void Warp::on_destroy_device(reshade::api::device* device) {
    if (g_dev.ready.load() && device && reinterpret_cast<ID3D12Device*>(device->get_native()) == g_dev.native) teardown();
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    g_ngx_device.Reset();
}

void Warp::on_init_command_list(reshade::api::command_list* cmd_list) {
    if (t_want_native_list && cmd_list) t_native_list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_list->get_native());
}

bool Warp::capture_hudless(ID3D12GraphicsCommandList* list, ID3D12Resource* src, uint32_t state, HudSource source, const uint32_t* extent) {
    if (!list || !src || !g_settings.hud_enable || !g_dev.ready.load(std::memory_order_acquire)) return false;
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    Frame& f = g_frame;
    if (!f.hud[0] || !f.hud[1]) return false;
    const uint64_t frame = g_presents.load();
    const int cur = g_hud_latest.load();
    const bool cur_this_frame = cur >= 0 && g_hud_frame[cur].load() == frame;
    if (cur_this_frame && g_hud_source[cur].load() > int(source)) return false;
    const HudCopy copy = hud_copy(src, extent);
    if (!copy.ok) return false;
    const int k = cur_this_frame ? cur : ((cur + 1) & 1);
    record_copy(list, src, D3D12_RESOURCE_STATES(state), f.hud[k].Get(), copy.use_box ? &copy.box : nullptr);
    g_hud_frame[k] = frame;
    g_hud_source[k] = int(source);
    g_hud_latest = k;
    ++g_captures[int(source)];
    return true;
}

// The newest of HSF's own copies with frame generation on: its game frame in the upper half, its HudSource in the lower.
std::atomic<uint64_t> g_fg_copy{0};

bool Warp::given_up(HudSource source) const {
    if (source == HudSource::pattern_merge && !g_merge_was_good.load(std::memory_order_relaxed) && g_other_proven.load(std::memory_order_relaxed)) return true;
    return g_copy_dropped[int(source)].load(std::memory_order_relaxed);
}

int Warp::copy_skip(HudSource source) const { return g_copy_skip[int(source)].load(std::memory_order_relaxed); }

bool Warp::wants_capture(HudSource source) const {
    if (!g_settings.enabled || !g_settings.hud_enable || !g_dev.ready.load(std::memory_order_relaxed)) return false;
    if (given_up(source)) return false;
    if (source == HudSource::pattern_merge && qpc_now() < g_merge_rest_until.load(std::memory_order_relaxed)) return false;
    if (qpc_now() < g_copy_rest_until[int(source)].load(std::memory_order_relaxed)) return false;
    if (saving_fg_tags()) return ms_since(hooks::g_info.sl_hudless_qpc.load()) > 1000.0;
    const int cur = g_hud_latest.load();
    return !(cur >= 0 && g_hud_frame[cur].load() == g_presents.load() && g_hud_source[cur].load() > int(source));
}

bool Warp::capture_hud_free(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, HudSource source, uint64_t game_frame,
                            uint64_t layer) {
    if (!saving_fg_tags()) return capture_hudless(list, texture, state, source);
    const uint64_t last = g_fg_copy.load();
    if (last >> 32 == uint32_t(game_frame) && int(uint32_t(last)) > int(source)) return false;  // a better one is there
    SlTag t;
    t.type = 2;
    t.list = list;
    t.resource = texture;
    t.state = state;
    t.has_index = true;
    t.index = uint32_t(game_frame);
    const CopyOrigin origin{reinterpret_cast<uint64_t>(texture), layer, state, GetCurrentThreadId()};
    if (!snapshot_fg_tag(g_tags_hudless, t, 0, source, origin)) return false;
    g_fg_copy = uint64_t(t.index) << 32 | uint32_t(source);
    return true;
}

bool Warp::capture_foreign(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, uint64_t game_frame, bool with_hud, uint64_t key) {
    if (!list || !texture || !g_settings.enabled || !g_settings.hud_enable || !saving_fg_tags() || !g_dev.pso_foreign_clear) return false;
    return copy_foreign(list, texture, state, uint32_t(game_frame), with_hud, g_foreign, key);
}

void Warp::cancel_foreign(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    g_foreign.book.Cancel(list);
}

bool Warp::capture_pieces(ID3D12GraphicsCommandList* list, ID3D12Resource* back_buffer, uint32_t state, uint64_t game_frame, bool with_pieces) {
    if (!g_settings.enabled || !g_settings.hud_enable || !g_settings.hud_pieces || !g_dev.pso_pieces_build || !g_dev.foreign_bins) return false;
    return copy_foreign(list, back_buffer, state, uint32_t(game_frame), with_pieces, g_pieces);
}

void Warp::list_sent(ID3D12GraphicsCommandList* list) {
    if (g_foreign_open.load(std::memory_order_relaxed) <= 0) return;
    // HSF's own Streamline route numbers a frame when the game shows it (frame_shown); elsewhere the game's frame tokens are right from the start.
    const bool number_now = ms_since(g_bring_shown_qpc.load()) > 1000.0;
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int open = 0;
    for (ForeignPairs* set : {&g_foreign, &g_pieces}) {
        set->book.Submit(list, number_now);
        for (int i = 0; i < kSlots; ++i) open += set->book[i].used && !set->book[i].submitted;
    }
    g_foreign_open = open;
}

void Warp::frame_shown(uint32_t index) {
    g_bring_shown_qpc = qpc_now();
    if (!saving_fg_tags()) return;
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    g_pieces.book.Show(index);
    const int k = g_foreign.book.Show(index);
    if (k < 0) {
        ++g_foreign.none;
    } else {
        ++g_foreign.shown;
        if (g_foreign.book[k].said != index) ++g_foreign.renamed;
    }
    if (!g_pieces.log_at) g_pieces.log_at = qpc_now();
    if (ms_since(g_pieces.log_at) >= 10000.0) {
        if (g_pieces.taken)
            logf(Log::info, "HUD pieces drawn before the game's screen effect: taken out of %llu frames in the last 10 s (%llu copies without a free slot)",
                 (unsigned long long)g_pieces.taken, (unsigned long long)g_pieces.no_slot);
        g_pieces.taken = g_pieces.no_slot = 0;
        g_pieces.log_at = qpc_now();
    }
    if (!g_foreign.log_at) g_foreign.log_at = qpc_now();
    if (ms_since(g_foreign.log_at) < 10000.0) return;
    if (g_foreign.shown)
        logf(Log::info, "HUD in the game's own colours, last 10 s: %llu frames with a pair before and with the HUD (%llu of them were recorded under another frame's number, now "
             "put right), %llu without; %llu used by the warp, %llu copies without a free slot", (unsigned long long)g_foreign.shown, (unsigned long long)g_foreign.renamed,
             (unsigned long long)g_foreign.none, (unsigned long long)g_foreign.taken, (unsigned long long)g_foreign.no_slot);
    g_foreign.shown = g_foreign.none = g_foreign.renamed = g_foreign.no_slot = g_foreign.taken = 0;
    g_foreign.log_at = qpc_now();
}

void Warp::overlay_before(ID3D12CommandQueue* queue, ID3D12Resource* back_buffer, uint32_t state) {
    if (!g_dev.ready.load() || !g_dev.pso_overlay || !g_dev.pso_paste || !queue || !back_buffer) return;
    std::lock_guard<std::mutex> lock(g_ov.mutex);
    g_ov.clean_ok = false;
    const D3D12_RESOURCE_DESC d = back_buffer->GetDesc();
    if (!ensure_overlay_locked(uint32_t(d.Width), d.Height, d.Format)) return;
    t_own_commands = true;
    ID3D12GraphicsCommandList* const list = begin_overlay_list();
    if (list) {
        record_copy(list, back_buffer, D3D12_RESOURCE_STATES(state), g_ov.clean.Get());
        submit_overlay_list(queue);
    }
    t_own_commands = false;
    g_ov.clean_ok = list != nullptr;
}

void Warp::overlay_after(ID3D12CommandQueue* queue, ID3D12Resource* back_buffer, uint32_t state) {
    if (!g_dev.ready.load() || !queue || !back_buffer) return;
    std::lock_guard<std::mutex> lock(g_ov.mutex);
    if (!g_ov.clean_ok) return;
    g_ov.clean_ok = false;
    const D3D12_RESOURCE_DESC d = back_buffer->GetDesc();
    if (uint32_t(d.Width) != g_ov.w || d.Height != g_ov.h || d.Format != g_ov.format) return;
    t_own_commands = true;
    ID3D12GraphicsCommandList* const list = begin_overlay_list();
    if (!list) {
        t_own_commands = false;
        return;
    }
    record_copy(list, back_buffer, D3D12_RESOURCE_STATES(state), g_ov.shown.Get());
    const int j = g_ov.next;
    g_ov.next ^= 1;
    ID3D12Resource* const count = g_ov.count[j].Get();
    ID3D12Resource* const layer = g_ov.layer[j].Get();
    barrier(list, count, kAllSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(count, 0, g_dev.zeros.Get(), 0, 16);
    D3D12_RESOURCE_BARRIER b[2] = {transition(count, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                   transition(layer, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(2, b);
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_dev.cs_rs.Get());
    const uint32_t size[2] = {g_ov.w, g_ov.h};
    list->SetComputeRoot32BitConstants(0, 2, size, 0);
    const UINT base = kOverlayBase + UINT(j) * kOverlaySetSize;
    list->SetComputeRootDescriptorTable(1, gpu_at(base));
    list->SetComputeRootDescriptorTable(2, gpu_at(base + 4));
    list->SetPipelineState(g_dev.pso_overlay.Get());
    list->Dispatch((g_ov.w + 15) / 16, (g_ov.h + 15) / 16, 1);
    D3D12_RESOURCE_BARRIER a[2] = {transition(count, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                   transition(layer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv)};
    list->ResourceBarrier(2, a);
    list->CopyBufferRegion(g_ov.readback.Get(), UINT64(j) * 16, count, 0, 16);
    barrier(list, count, D3D12_RESOURCE_STATE_COPY_SOURCE, kAllSrv);
    submit_overlay_list(queue);
    t_own_commands = false;
    g_ov.ready = j;
    g_ov.built_qpc = qpc_now();
    ++g_ov.builds;
    if (!g_ov.log_at) g_ov.log_at = qpc_now();
    if (ms_since(g_ov.log_at) >= 10000.0) {
        // The other layer's count: finished on the GPU by now (a frame ago).
        const uint32_t pixels = g_ov.counts ? g_ov.counts[(j ^ 1) * 4] : 0;
        const double share = double(pixels) / (double(g_ov.w) * double(g_ov.h));
        logf(Log::info, "overlay layer (HSF's and ReShade's menus, laid over the warped pictures): %llu made, %llu taken out of the warp, %llu laid over in the last 10 s; the last %u pixels (%.1f%% of the picture)%s",
             (unsigned long long)g_ov.builds, (unsigned long long)g_ov.scrubs, (unsigned long long)g_ov.pastes, pixels, 100.0 * share,
             share > kOverlayMostShare ? ", too big to be overlays: not laid over" : "");
        g_ov.builds = g_ov.pastes = g_ov.scrubs = 0;
        g_ov.log_at = qpc_now();
    }
}

bool Warp::capture_with_hud(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state, uint32_t width, uint32_t height) {
    if (!list || !texture || !g_settings.enabled || !g_settings.hud_enable || !g_settings.hud_pair || !saving_fg_tags()) return false;
    // Only right after the HUD-less copy of the same frame (the HUD draw lies between them).
    if (ms_since(g_hudless_qpc.load()) > 50.0) return false;
    SlTag t;
    t.type = 2;
    t.list = list;
    t.resource = texture;
    t.state = state;
    t.has_index = true;
    t.index = g_hudless_index.load();
    t.extent[2] = width;
    t.extent[3] = height;
    if (!snapshot_fg_tag(g_tags_hud_pic, t)) return false;
    g_pair_copies.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Warp::invalidate_capture(HudSource source, uint64_t game_frame) {
    {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        const int cur = g_hud_latest.load();
        if (cur >= 0 && g_hud_frame[cur].load() == g_presents.load() && g_hud_source[cur].load() == int(source)) g_hud_frame[cur] = ~0ull;
    }
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    for (TagEntry& e : g_tags_hudless.e)
        if (e.res && e.snapshot && e.source == source && e.index == uint32_t(game_frame) && !e.read_until) e.qpc = 0;  // too old for pick_fg_tag
}

void Warp::on_sl_tag(const SlTag& t) {
    if (!t.resource || !g_settings.enabled) return;
    if (t.type == 2) {  // HUD-less colour
        if (!g_settings.hud_enable || !g_settings.hud_streamline) return;
        if (t.until_present) {
            // Still valid at present, maybe not yet drawn now: copied when the frame is captured.
            store_tag(g_tags_hudless, t);
        } else if (t.has_index && saving_fg_tags()) {
            // FG matches the game frame. Never substitute an unindexed copy if the ring is busy.
            if (snapshot_fg_tag(g_tags_hudless, t)) {
                g_hudless_index = t.index;
                g_hudless_qpc = qpc_now();
            }
        } else if (t.state != ~0u) {
            // Ordinary capture only needs the picture for this Present.
            capture_hudless(t.list, t.resource, t.state, HudSource::streamline, t.extent);
        }
    } else if (t.type == 23 || t.type == 69) {
        if (t.until_present && t.has_index && g_settings.hud_enable && g_settings.hud_streamline)
            store_tag(t.type == 69 ? g_tags_alpha : g_tags_ui, t);
    } else if (t.type == 1) {  // motion vectors, only read together with this frame's depth
        if (!t.has_index || !character_protection(g_settings)) return;
        if (t.until_present) store_tag(g_tags_motion, t);
        else snapshot_fg_tag(g_tags_motion, t);
    } else if (t.type == 0) {
        if (!g_settings.use_depth) return;
        if (t.until_present) {
            store_tag(g_tags_depth, t);
            g_sl_depth_qpc = qpc_now();
        } else if (snapshot_fg_tag(g_tags_depth, t)) {
            g_snapshot_depth_qpc = qpc_now();
        }
    }
}

void Warp::note_ngx_device(ID3D12Device* device) { note_device_for_ngx(device); }

void Warp::on_dlss_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h,
                         bool inverted, int64_t camera_qpc) {
    note_ngx_list(list);
    // The weapon mask reads it, and the warp when the game tags no depth for Streamline.
    const bool tagged = ms_since(g_sl_depth_qpc.load()) <= 1000.0 ||
                        (g_settings.fg_support && ms_since(g_snapshot_depth_qpc.load()) <= 1000.0);
    const bool wanted = g_settings.weapon_mask || (g_settings.use_depth && (camera_qpc || !tagged));
    if (!wanted || ms_since(g_bring_depth_qpc.load()) <= 1000.0) return;  // (the frame's own depth comes at its present: bring_depth)
    copy_depth(list, depth, bx, by, w, h, inverted, camera_qpc, uint32_t(hooks::game_frame()), false);
}

void Warp::bring_depth(ID3D12CommandQueue* queue, ID3D12Resource* depth, bool inverted, uint32_t index, const uint32_t area[4]) {
    if (!g_settings.enabled || !g_settings.use_depth || !g_settings.bring_depth || !g_dev.ready.load() || !queue || !depth) return;
    const D3D12_RESOURCE_DESC d = depth->GetDesc();
    uint32_t bx = 0, by = 0, w = uint32_t(d.Width), h = d.Height;
    if (area && area[2] && area[3] && uint64_t(area[0]) + area[2] <= d.Width && uint64_t(area[1]) + area[3] <= d.Height) bx = area[0], by = area[1], w = area[2], h = area[3];
    std::lock_guard<std::mutex> lock(g_ov.mutex);
    t_own_commands = true;
    if (ID3D12GraphicsCommandList* const list = begin_overlay_list()) {
        copy_depth(list, depth, bx, by, w, h, inverted, 0, index, true);
        submit_overlay_list(queue);
        g_bring_depth_qpc = qpc_now();
    }
    t_own_commands = false;
}

void Warp::copy_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h, bool inverted, int64_t camera_qpc,
                      uint32_t game_frame, bool brought) {
    if (!g_settings.enabled || !list || !depth || !w || !h) return;
    std::shared_lock<std::shared_mutex> dev_lock(g_dev_lock, std::try_to_lock);
    if (!dev_lock.owns_lock() || !g_dev.ready.load(std::memory_order_acquire)) return;
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    {
        ComPtr<ID3D12Device> d;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || d.Get() != g_dev.dev.Get()) return;
    }
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    const DXGI_FORMAT srv = depth_srv_format(dd.Format);
    if (srv == DXGI_FORMAT_UNKNOWN || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.SampleDesc.Count != 1) return;
    if (uint64_t(bx) + w > dd.Width || uint64_t(by) + h > dd.Height) return;

    std::lock_guard<std::mutex> lock(g_depth_mutex);
    const int k = g_depth_next;
    g_depth_next = (k + 1) % kDepthEntries;
    DepthEntry& e = g_depth[k];
    if (!e.tex || e.tex_w < w || e.tex_h < h) {
        bury(std::move(e.tex));
        e = DepthEntry{};
        e.tex = make_texture(uint32_t(dd.Width), dd.Height, kDepthCopyFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr,
                             L"HSF Reflex 2 depth copy");
        if (!e.tex) return;
        e.tex_w = uint32_t(dd.Width);
        e.tex_h = dd.Height;
    }
    const UINT set = kDepthBase + (g_depth_set_next++ % kDepthSets) * kDepthSetSize;
    write_srv(set + 0, depth, srv);
    write_uav(set + 4, e.tex.Get(), kDepthCopyFormat);

    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_dev.cs_rs.Get());
    list->SetPipelineState(g_dev.pso_depth_copy.Get());
    const uint32_t c[4] = {w, h, bx, by};
    list->SetComputeRoot32BitConstants(0, 4, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu_at(set + 0));
    list->SetComputeRootDescriptorTable(2, gpu_at(set + 4));
    barrier(list, e.tex.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    barrier(list, e.tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);

    static bool logged = false;
    if (!logged) logf(Log::info, "depth: copied %s (%ux%u format %u), as the game tags none", brought ? "at each frame's present" : "after the game's DLSS", w, h, unsigned(dd.Format));
    logged = true;

    e.w = w;
    e.h = h;
    e.inverted = inverted;
    e.frame = g_presents.load();
    e.game_frame = game_frame;
    e.camera_qpc = camera_qpc;
    g_depth_latest = k;
}

void Warp::on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, uint32_t back_buffer_state) {
    on_frame(queue, swapchain ? swapchain->get_device() : nullptr, swapchain ? swapchain->get_current_back_buffer().handle : 0, back_buffer_state);
}

void Warp::on_frame(reshade::api::command_queue* queue, reshade::api::device* rdev, uint64_t back_buffer, uint32_t back_buffer_state) {
    const bool ok = rdev && queue && back_buffer && rdev->get_api() == reshade::api::device_api::d3d12;
    frame_at(ok ? queue : nullptr, ok ? reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()) : nullptr,
             ok ? reinterpret_cast<ID3D12Device*>(rdev->get_native()) : nullptr, ok ? reinterpret_cast<ID3D12Resource*>(back_buffer) : nullptr,
             back_buffer_state);
}

void Warp::on_native_frame(ID3D12CommandQueue* queue, ID3D12Device* device, ID3D12Resource* back_buffer, uint32_t back_buffer_state) {
    frame_at(nullptr, queue, device, back_buffer, back_buffer_state);
}

void Warp::frame_at(reshade::api::command_queue* rqueue, ID3D12CommandQueue* native_queue, ID3D12Device* native_device, ID3D12Resource* bb,
                    uint32_t back_buffer_state) {
    t_bb_state = D3D12_RESOURCE_STATES(back_buffer_state);
    const uint64_t frame = g_presents.load();
    struct Advance {
        ~Advance() { g_presents.fetch_add(1); }
    } advance;
    if (!native_queue || !native_device || !bb) {
        WarpStatus st;
        std::snprintf(st.state, sizeof(st.state), "could not read the swap chain's queue, device or picture (see HSF.log)");
        publish(st, frame);
        return;
    }

    // Switched off: the textures (a few hundred MB at 4K) stay for a while, so that switching back and forth to compare is instant. By the time they go, no command
    // list of the game's that copied into them is still waiting for the GPU.
    static int64_t off_since = 0;
    if (!g_settings.enabled) {
        if (!off_since) off_since = qpc_now();
        if (g_dev.ready.load() && ms_since(off_since) > 20000.0) {
            teardown();
            logf(Log::info, "off for 20 s: its textures are freed");
        }
        WarpStatus st;
        std::snprintf(st.state, sizeof(st.state), "off");
        publish(st, frame);
        return;
    }
    off_since = 0;

    hooks::poll();
    track_fg();
    dig(frame);
    {
        const int64_t now = qpc_now();
        // A burst of closely spaced generated presents skews averages of reciprocal intervals.
        static int64_t start = now;
        static bool fg = g_fg.on;
        static unsigned frames = 0, pictures = 0;
        const double ms = qpc_ms(now - start);
        if (fg != g_fg.on || ms > 2000.0) {
            fg = g_fg.on;
            start = now;
            frames = pictures = 0;
            g_game_fps = g_picture_fps = 0;
        } else if (ms >= 1000.0) {
            g_game_fps = float(frames * 1000.0 / ms);
            g_picture_fps = float(pictures * 1000.0 / ms);
            start = now;
            frames = pictures = 0;
        }
        ++pictures;
        if (!fg || (g_fg.by_index && g_fg.cadence.place == 0)) ++frames;
    }

    int64_t mx = 0, my = 0;
    g_input.read(mx, my);
    g_hist_x[frame % 32] = mx;
    g_hist_y[frame % 32] = my;
    g_hist_qpc[frame % 32] = qpc_now();

    log_camera_changes();
    {
        // The measured sensitivity is kept for the next start (written at most every 10 seconds).
        static int64_t last_save = 0;
        if (ms_since(last_save) > 10000.0 && camera::take_sensitivity_update()) {
            last_save = qpc_now();
            save_sensitivity();
            const camera::Sensitivity m = camera::measured();
            logf(Log::info, "sensitivity measured from the game's camera: %.5f deg per count horizontally (%d stretches), %.5f vertically (%d, %s)",
                 std::fabs(m.yaw), m.yaw_samples, std::fabs(m.pitch), m.pitch_samples, m.pitch > 0.0f ? "inverted" : "not inverted");
        }
    }

    WarpStatus st;
    if (g_reset_requested.exchange(false)) {
        logf(Log::info, "the game created a new device; making everything again");
        teardown();
    }

    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    st.width = uint32_t(bbd.Width);
    st.height = bbd.Height;

    static fg::FgWait fg_wait;
    // HSF's flow camera measures the mouse from the mouse history, which the latch thread fills. It starts with the device objects, after this pause, so
    // while the warp waits for that measurement it would never come (2026-12-20, Village: paused for good, no turns kept).
    if (flowcam::Learning()) start_latch();
    if (const char* skip = skip_reason(is_foreground())) {
        st.paused = true;
        std::snprintf(st.state, sizeof(st.state), "%s", skip);
        fg_wait.paused();
        publish(st, frame);
        return;
    }
    const bool gave_up = fg_wait.gave_up;
    if (fg_wait.hold(g_settings.fg_wanted, g_fg.on, qpc_ms(qpc_now()))) {
        std::snprintf(st.state, sizeof(st.state), "waiting for frame generation to start");
        publish(st, frame);
        return;
    }
    if (fg_wait.gave_up && !gave_up) logf(Log::info, "frame generation did not start in %.0f s: warping without it", fg::FgWait::kMostMs / 1000.0);
    if (bbd.SampleDesc.Count != 1 || !bbd.Width || !bbd.Height) {
        std::snprintf(st.state, sizeof(st.state), "unsupported back buffer (multisampled)");
        publish(st, frame);
        return;
    }
    if (!init_device(native_device, st.state, sizeof(st.state))) {
        publish(st, frame);
        return;
    }
    warp_in_band(rqueue, native_queue, bb, frame, st);
    publish(st, frame);
}

void Warp::stop() {
    if (g_dev.ready.load()) teardown();
}

}  // namespace hsf::reflex2
