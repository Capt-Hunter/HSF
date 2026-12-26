// Ported from Reflex2Warp v0.6.1's hooks.cpp by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF: the hooks on
// Streamline and NGX are HSF's own (sl_game.cpp, ngx_input.cpp), which hand their calls over here. See feed.h.
#include "feed.h"

#include <d3d12.h>
#include <nvsdk_ngx_defs.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <new>

#include "../hook_patch.h"
#include "../ngx_input.h"
#include "../sl_game.h"
#include "camera.h"
#include "mouse.h"
#include "settings.h"
#include "warp.h"

namespace hsf::reflex2::hooks {

Info g_info;

namespace {

bool safe_read(const void* p, void* out, size_t n) {
    __try {
        std::memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Streamline structures begin with BaseStructure { next, StructType (a GUID), version }.
bool guid_is(const uint8_t* structure, uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t (&d4)[8]) {
    uint8_t g[16];
    if (!safe_read(structure + 8, g, 16)) return false;
    uint32_t a;
    uint16_t b, c;
    std::memcpy(&a, g, 4);
    std::memcpy(&b, g + 4, 2);
    std::memcpy(&c, g + 6, 2);
    return a == d1 && b == d2 && c == d3 && std::memcmp(g + 8, d4, 8) == 0;
}
constexpr uint8_t kConstantsD4[8] = {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe};    // sl::Constants
constexpr uint8_t kResourceTagD4[8] = {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53};  // sl::ResourceTag
constexpr uint8_t kResourceD4[8] = {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61};     // sl::Resource

// ----------------------------------------------------------------------------------------------------
// NGX (_nvngx.dll), through ngx_input.cpp's hooks
// ----------------------------------------------------------------------------------------------------

using hsf::ngx::Parameter;
NgxApi g_api{};
std::atomic<bool> g_api_ready{false};
std::atomic<uint32_t> g_render_w{0}, g_render_h{0};

// Feature handles are opaque: which handle belongs to which feature.
struct HandleSlot {
    const void* handle = nullptr;
    int feature = -1;
};
std::mutex g_handles_mutex;
HandleSlot g_handles[64];

void remember(const void* h, int feature) {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    for (auto& s : g_handles)
        if (s.handle == h) {
            s.feature = feature;
            return;
        }
    for (auto& s : g_handles)
        if (s.handle == nullptr) {
            s.handle = h;
            s.feature = feature;
            return;
        }
    auto& s = g_handles[(reinterpret_cast<uintptr_t>(h) >> 4) % 64];
    s.handle = h;
    s.feature = feature;
}
int feature_of(const void* h) {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    for (const auto& s : g_handles)
        if (s.handle == h) return s.feature;
    return -1;
}

bool is_dlss(int feature) { return feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction; }

int64_t on_ngx_camera(const float w2v[16], const float v2c[16]);

void on_created(int feature, const Parameter* params, const void* handle) {
    if (!handle) return;
    remember(handle, feature);
    if (!is_dlss(feature) || !params) return;
    unsigned int v = 0;
    int flags = 0;
    if (params->Get("Width", &v) == NVSDK_NGX_Result_Success) g_render_w = v;
    if (params->Get("Height", &v) == NVSDK_NGX_Result_Success) g_render_h = v;
    if (params->Get("DLSS.Feature.Create.Flags", &flags) == NVSDK_NGX_Result_Success)
        g_info.dlss_depth_inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) ? 1 : 0;
}

// What is read of a call before NGX runs (the game may release its parameter values after the evaluation), for after it.
struct Call {
    int feature = -1;
    ID3D12Resource* depth = nullptr;
    bool camera = false;
    float w2v[16], v2c[16];
};
static_assert(sizeof(Call) <= hsf::ngx::WATCH_BYTES);

void before_evaluate(const void* handle, const Parameter* params, void* bytes) {
    Call& c = *new (bytes) Call{};
    if (!g_settings.enabled || !handle || !params) return;
    c.feature = feature_of(handle);
    if (params->Get("Depth", &c.depth) != NVSDK_NGX_Result_Success) c.depth = nullptr;
    // DLSS Ray Reconstruction (and some super resolution paths) pass the camera matrices as void pointers.
    if (c.feature < 0 || is_dlss(c.feature)) {
        void* w2v = nullptr;
        void* v2c = nullptr;
        c.camera = params->Get("WorldToViewMatrix", &w2v) == NVSDK_NGX_Result_Success && params->Get("ViewToClipMatrix", &v2c) == NVSDK_NGX_Result_Success &&
                   w2v && v2c && safe_read(w2v, c.w2v, sizeof(c.w2v)) && safe_read(v2c, c.v2c, sizeof(c.v2c));
    }
    if (c.feature < 0) {
        // Created before HSF's hook was in: a guess from the parameters. Only DLSS Ray Reconstruction has camera matrices. Frame generation's own entries come
        // second, as Streamline keeps them in the block DLSS uses too.
        unsigned int enable = 0;
        ID3D12Resource* motion = nullptr;
        if (c.camera) c.feature = NVSDK_NGX_Feature_RayReconstruction;
        else if (params->Get("DLSSG.EnableInterp", &enable) == NVSDK_NGX_Result_Success) c.feature = NVSDK_NGX_Feature_FrameGeneration;
        else if (c.depth && params->Get("MotionVectors", &motion) == NVSDK_NGX_Result_Success && motion) c.feature = NVSDK_NGX_Feature_SuperSampling;
        if (c.feature >= 0) remember(handle, c.feature);
    }
}

void after_evaluate(ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, int result, const void* bytes) {
    const Call& c = *static_cast<const Call*>(bytes);
    if (!g_settings.enabled || !handle || !params || !NVSDK_NGX_SUCCEED(result)) return;
    const int64_t camera_qpc = c.camera ? on_ngx_camera(c.w2v, c.v2c) : 0;
    if (c.feature == NVSDK_NGX_Feature_FrameGeneration) {
        unsigned int enable = 1;
        if (params->Get("DLSSG.EnableInterp", &enable) != NVSDK_NGX_Result_Success) enable = 1;
        if (enable) g_info.fg_qpc = qpc_now();
    } else if (is_dlss(c.feature) && c.depth && list) {
        g_info.dlss_qpc = qpc_now();
        unsigned int bx = 0, by = 0, w = 0, h = 0;
        params->Get("DLSS.Input.Depth.Subrect.Base.X", &bx);
        params->Get("DLSS.Input.Depth.Subrect.Base.Y", &by);
        params->Get("DLSS.Render.Subrect.Dimensions.Width", &w);
        params->Get("DLSS.Render.Subrect.Dimensions.Height", &h);
        if (!w || !h) {
            w = g_render_w;
            h = g_render_h;
        }
        int inverted = g_info.dlss_depth_inverted;
        if (inverted < 0) inverted = g_info.sl_depth_inverted;
        if (inverted < 0) inverted = 1;  // most engines that ship DLSS use reversed Z
        // Recorded after DLSS on the same command list: NGX has already replaced the list's descriptor heaps and pipeline state, which the game restores after
        // every evaluation.
        g_warp.on_dlss_depth(list, c.depth, bx, by, w, h, inverted != 0, camera_qpc);
    }
}

void find_ngx() {
    hsf::ngx::CoreCalls core;
    if (!hsf::ngx::Core(&core)) return;
    const auto call = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(core.module), name)); };
    void* const allocate = call("NVSDK_NGX_D3D12_AllocateParameters");
    void* const destroy = call("NVSDK_NGX_D3D12_DestroyParameters");
    void* const release = call("NVSDK_NGX_D3D12_ReleaseFeature");
    if (!core.create || !core.evaluate || !allocate || !destroy || !release) {
        static bool logged = false;
        if (!logged) logf(Log::error, "the NGX core has no D3D12 entry points");
        logged = true;
        return;
    }
    g_api.create_feature = reinterpret_cast<decltype(g_api.create_feature)>(core.create);
    g_api.evaluate_feature = reinterpret_cast<decltype(g_api.evaluate_feature)>(core.evaluate);
    hsf::ngx::FrontDoor front{};
    if (g_settings.ngx_front_door && hsf::ngx::Front(&front)) {
        g_api.create_feature = reinterpret_cast<decltype(g_api.create_feature)>(front.create);
        g_api.evaluate_feature = reinterpret_cast<decltype(g_api.evaluate_feature)>(front.evaluate);
        g_api.front = true;
    }
    logf(Log::info, "Frame Warp calls NGX %s", g_api.front ? "through the front door, like the game (no lock-order stall with other DLSS add-ons)"
                                                           : g_settings.ngx_front_door ? "past HSF's hook (HSF's NGX hook is not in)" : "past HSF's hook (Reflex2NgxFrontDoor=0)");
    g_api.allocate_parameters = reinterpret_cast<decltype(g_api.allocate_parameters)>(allocate);
    g_api.destroy_parameters = reinterpret_cast<decltype(g_api.destroy_parameters)>(destroy);
    g_api.release_feature = reinterpret_cast<decltype(g_api.release_feature)>(release);
    g_api_ready = true;
}

// ----------------------------------------------------------------------------------------------------
// Streamline (sl.interposer.dll), through sl_game.cpp's hooks
// ----------------------------------------------------------------------------------------------------

constexpr uint32_t kBufferTypeDepth = 0;        // sl::kBufferTypeDepth
constexpr uint32_t kBufferTypeMotion = 1;       // sl::kBufferTypeMotionVectors
constexpr uint32_t kBufferTypeHudless = 2;      // sl::kBufferTypeHUDLessColor
constexpr uint32_t kBufferTypeUi = 23;          // sl::kBufferTypeUIColorAndAlpha
constexpr uint32_t kBufferTypeUiAlpha = 69;     // sl::kBufferTypeUIAlpha
constexpr uint32_t kLifecycleUntilPresent = 1;  // sl::ResourceLifecycle::eValidUntilPresent
// Every kind of Streamline tag is logged once (what a game hands over tells how its HUD could be found).
std::atomic<uint64_t> g_tag_types_seen[2];
bool first_tag_of_type(uint32_t type) {
    if (type >= 128) return false;
    const uint64_t bit = 1ull << (type & 63);
    return (g_tag_types_seen[type >> 6].fetch_or(bit) & bit) == 0;
}
const char* tag_name(uint32_t type) {
    switch (type) {
        case 0: return "depth";
        case 1: return "motion vectors";
        case 2: return "HUD-less colour";
        case 3: return "upscaler input colour";
        case 4: return "upscaler output colour";
        case 13: return "exposure";
        case 23: return "UI colour and alpha";
        case 53: return "back buffer";
        case 54: return "no-warp mask";
        case 69: return "UI alpha";
        default: return "other";
    }
}

ID3D12Resource* as_texture(void* native) {
    ID3D12Resource* r = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(native)->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    if (r && r->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        r->Release();
        return nullptr;
    }
    return r;
}
ID3D12GraphicsCommandList* as_list(void* native) {
    ID3D12GraphicsCommandList* l = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(native)->QueryInterface(__uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&l))))
            return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return l;
}

// ReShade.log notes when the HUD-less tag comes with another texture, size or area than before (games may
// tag it once and keep it, or tag a new one when the resolution changes). A limited number of times.
void log_hudless_change(ID3D12Resource* r, uint32_t state, const uint32_t extent[4], uint32_t lifecycle, bool first) {
    static std::mutex mutex;
    static ID3D12Resource* last = nullptr;
    static uint32_t last_extent[4] = {};
    static int logs = 0;
    std::lock_guard<std::mutex> lock(mutex);
    if (r == last && std::memcmp(extent, last_extent, sizeof(last_extent)) == 0) return;
    last = r;
    std::memcpy(last_extent, extent, sizeof(last_extent));
    if (first || ++logs > 20) return;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    logf(Log::info, "Streamline HUD-less tag: now %llux%u, format %d, state 0x%X, area %ux%u at %u,%u, %s ",
         static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), state, extent[2], extent[3], extent[1], extent[0],
         lifecycle == kLifecycleUntilPresent ? "valid until present" : "valid only now");
}

void handle_tags(const void* tags, uint32_t count, void* cmd, bool has_index, uint32_t index) {
    if (!tags || !count || count > 64) return;
    const auto* base = static_cast<const uint8_t*>(tags);
    if (!guid_is(base, 0x4c6a5aad, 0xb445, 0x496c, kResourceTagD4)) return;
    // sl::ResourceTag grew over Streamline versions: the stride is the distance to the next tag's GUID.
    size_t stride = 64;
    if (count > 1) {
        stride = 0;
        for (size_t s = 48; s <= 256 && !stride; s += 8)
            if (guid_is(base + s, 0x4c6a5aad, 0xb445, 0x496c, kResourceTagD4)) stride = s;
        if (!stride) return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* tag = base + i * stride;
        const uint8_t* res = nullptr;
        uint32_t type = 0, lifecycle = 0;
        if (!safe_read(tag + 32, &res, 8) || !safe_read(tag + 40, &type, 4) || !safe_read(tag + 44, &lifecycle, 4)) continue;
        if (!res || !guid_is(res, 0x3a9d70cf, 0x2418, 0x4b72, kResourceD4)) continue;
        const bool first = first_tag_of_type(type);
        const bool wanted = type == kBufferTypeHudless || type == kBufferTypeDepth || type == kBufferTypeUi || type == kBufferTypeUiAlpha ||
                            (type == kBufferTypeMotion && character_protection(g_settings));
        if (!wanted && !first) continue;
        uint8_t rtype = 0xFF;
        void* native = nullptr;
        uint32_t state = 0;
        if (!safe_read(res + 32, &rtype, 1) || !safe_read(res + 40, &native, 8) || !safe_read(res + 64, &state, 4)) continue;
        if (rtype != 0 /* eTex2d */ || !native) {
            if (first) logf(Log::info, "Streamline tag: %s (type %u), not a texture, lifecycle %u", tag_name(type), type, lifecycle);
            continue;
        }
        uint32_t extent[4] = {};  // sl::Extent: top, left, width, height
        if (!safe_read(tag + 48, extent, sizeof(extent))) std::memset(extent, 0, sizeof(extent));
        ID3D12Resource* r = as_texture(native);
        if (!r) continue;
        if (first) {
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            char frame[48] = "no frame token";
            if (has_index) std::snprintf(frame, sizeof(frame), "frame %u", index);
            logf(Log::info, "Streamline tag: %s (type %u), %llux%u, format %d, state 0x%X, area %ux%u at %u,%u, %s, %s, %s", tag_name(type), type,
                 static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), state, extent[2], extent[3], extent[1], extent[0],
                 lifecycle == kLifecycleUntilPresent ? "valid until present" : "valid only now", cmd ? "with a command list" : "no command list",
                 frame);
        }
        if (!wanted) {
            r->Release();
            continue;
        }
        ID3D12GraphicsCommandList* list = cmd ? as_list(cmd) : nullptr;
        if (type == kBufferTypeHudless) {
            g_info.sl_hudless_qpc = qpc_now();
            log_hudless_change(r, state, extent, lifecycle, first);
        }
        SlTag t;
        t.type = type;
        t.list = list;
        t.resource = r;
        t.state = state;
        t.until_present = lifecycle == kLifecycleUntilPresent;
        std::memcpy(t.extent, extent, sizeof(extent));
        t.has_index = has_index;
        t.index = index;
        if (type == kBufferTypeDepth && has_index) {
            g_info.tagged_index = index;
            g_info.tagged_qpc = qpc_now();
        }
        g_warp.on_sl_tag(t);
        if (list) list->Release();
        r->Release();
    }
}

// View distance w of a depth value d: w = |b / (d - a)|. From the projection matrix when it is a
// perspective one, otherwise from the near and far planes. `mirrored`: the matrix has near at 0 while the depth texture
// has it at 1, or the other way round (AC Shadows), so the matrix's depth is 1 - d. Taken as it is, such a matrix puts
// the whole scene right in front of the camera, and the smallest movement of the eye throws the picture aside.
bool linearization(const float* m, float near_plane, float far_plane, int inverted, float& a, float& b, bool& mirrored) {
    mirrored = false;
    const auto one = [](float v) { return std::fabs(std::fabs(v) - 1.0f) < 1e-3f; };
    const auto zero = [](float v) { return std::fabs(v) < 1e-5f; };
    // Row vectors (clip = v * P): clip.w = z * P[2][3], clip.z = z * P[2][2] + P[3][2].
    // Column vectors (clip = P * v): clip.w = P[3][2] * z, clip.z = P[2][2] * z + P[2][3].
    // Either way d = (P22 z + B) / (C z) with C = +-1, so w = C z = B / (d - P22 / C).
    float c = 0.0f, bb = 0.0f;
    if (one(m[11]) && zero(m[15]) && zero(m[3]) && zero(m[7])) {
        c = m[11];
        bb = m[14];
    } else if (one(m[14]) && zero(m[15]) && zero(m[12]) && zero(m[13])) {
        c = m[14];
        bb = m[11];
    }
    if (c != 0.0f && std::isfinite(m[10]) && std::isfinite(bb) && std::fabs(bb) > 1e-12f) {
        a = m[10] / c;
        b = bb;
        const bool near_at_one = std::fabs(1.0f - a) > std::fabs(a);  // the larger |d - a| is the nearer one
        if (inverted >= 0 && near_at_one != (inverted == 1)) {
            a = 1.0f - a;
            b = -b;
            mirrored = true;
        }
        return true;
    }
    if (!(near_plane > 0.0f) || near_plane > 1e30f || inverted < 0) return false;
    if (!std::isfinite(far_plane) || far_plane <= near_plane || far_plane > 1e30f) {  // infinite far plane
        if (inverted != 1) return false;
        a = 0.0f;  // d = n / w
        b = near_plane;
        return true;
    }
    const float n = near_plane, f = far_plane;
    if (inverted) {
        a = -n / (f - n);
        b = n * f / (f - n);
    } else {
        a = f / (f - n);
        b = -n * f / (f - n);
    }
    return true;
}

bool unit(float* v) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!std::isfinite(len) || len < 0.5f || len > 2.0f) return false;
    for (int i = 0; i < 3; ++i) v[i] /= len;
    return true;
}

std::atomic<uint32_t> g_main_viewport{~0u};

}  // namespace

bool decode_camera(const float in_w[16], const float in_p[16], int inverted, camera::FrameCam& c) {
    c = {};
    const auto ok = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e20f; };
    for (int i = 0; i < 16; ++i)
        if (!ok(in_w[i]) || !ok(in_p[i])) return false;
    float w[16], p[16];
    std::memcpy(w, in_w, sizeof(w));
    std::memcpy(p, in_p, sizeof(p));

    // In row-vector convention a view matrix has its camera axes in the columns and the translation in row 3.
    // Some engines pass the transposed (column-vector) form; accept both.
    const auto read_axes = [&](const float* m, float right[3], float up[3], float zaxis[3]) {
        right[0] = m[0]; right[1] = m[4]; right[2] = m[8];
        up[0] = m[1]; up[1] = m[5]; up[2] = m[9];
        zaxis[0] = m[2]; zaxis[1] = m[6]; zaxis[2] = m[10];
        if (std::fabs(m[3]) > 1e-3f || std::fabs(m[7]) > 1e-3f || std::fabs(m[11]) > 1e-3f || std::fabs(m[15] - 1.0f) > 1e-2f) return false;
        const float lr = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        const float lu = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        const float lf = std::sqrt(zaxis[0] * zaxis[0] + zaxis[1] * zaxis[1] + zaxis[2] * zaxis[2]);
        if (std::fabs(lr - 1.0f) > 0.02f || std::fabs(lu - 1.0f) > 0.02f || std::fabs(lf - 1.0f) > 0.02f) return false;
        if (std::fabs(right[0] * up[0] + right[1] * up[1] + right[2] * up[2]) > 0.02f ||
            std::fabs(right[0] * zaxis[0] + right[1] * zaxis[1] + right[2] * zaxis[2]) > 0.02f ||
            std::fabs(up[0] * zaxis[0] + up[1] * zaxis[1] + up[2] * zaxis[2]) > 0.02f) return false;
        return true;
    };
    float right[3], up[3], zaxis[3];
    // At the world origin there is no translation to distinguish a view matrix from its
    // transpose. The perspective divide gives a second clue about the storage order.
    const auto unit_w = [](float x) { return std::fabs(std::fabs(x) - 1.0f) < 1e-3f; };
    if ((!unit_w(p[11]) && unit_w(p[14])) || !read_axes(w, right, up, zaxis)) {
        float wt[16];
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k) wt[r * 4 + k] = w[k * 4 + r];
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k) p[r * 4 + k] = in_p[k * 4 + r];
        std::memcpy(w, wt, sizeof(w));
        if (!read_axes(w, right, up, zaxis)) return false;
    }
    if (!unit_w(p[11]) || std::fabs(p[15]) > 1e-5f || std::fabs(p[0]) < 0.05f || std::fabs(p[5]) < 0.05f) return false;
    // View space looks along +Z in Direct3D's left-handed convention; a right-handed projection (negative P[11])
    // has its column 2 pointing backwards. Use the actual view direction for the camera model.
    const float fwd_sign = p[11] < 0.0f ? -1.0f : 1.0f;
    float fwd[3] = {zaxis[0] * fwd_sign, zaxis[1] * fwd_sign, zaxis[2] * fwd_sign};
    const float pos[3] = {
        -(w[12] * right[0] + w[13] * up[0] + w[14] * zaxis[0]),
        -(w[12] * right[1] + w[13] * up[1] + w[14] * zaxis[1]),
        -(w[12] * right[2] + w[13] * up[2] + w[14] * zaxis[2]),
    };
    c.ngx = true;
    c.vfov = 2.0f * std::atan(1.0f / std::fabs(p[5]));
    c.aspect = std::fabs(p[5] / p[0]);
    if (!(c.vfov > 0.05f && c.vfov < 3.0f && c.aspect > 0.1f && c.aspect < 16.0f)) return false;
    c.inverted = inverted;
    // Only a flag the game really gave can overrule its matrix.
    bool mirrored = false;
    c.depth_ok = linearization(p, 0.0f, 0.0f, g_info.dlss_depth_inverted.load() >= 0 ? inverted : -1, c.lin_a, c.lin_b, mirrored);
    if (c.depth_ok) {
        const auto dist = [&](float d) {
            const float d2 = std::fabs(c.lin_b / (d - c.lin_a));
            return std::isfinite(d2) ? d2 : 3.0e38f;
        };
        c.near_dist = std::min(dist(0.0f), dist(1.0f));
        c.depth_ok = c.near_dist > 0.0f && c.near_dist < 1e6f;
    }
    // A slight camera roll makes both components of "right" close to zero when looking along Y or Z.
    // Break the tie with the up vector so a pan across that direction doesn't swap vertical axes.
    const float ry = std::fabs(right[1]), rz = std::fabs(right[2]);
    const int axis = std::fabs(ry - rz) < 0.08f ? (std::fabs(up[2]) > std::fabs(up[1]) ? 2 : 1) : (rz < ry ? 2 : 1);
    const float side = up[axis] < 0.0f ? -1.0f : 1.0f;
    c.up_axis = axis;
    c.pitch = std::asin(std::clamp(fwd[axis] * side, -1.0f, 1.0f));
    std::memcpy(c.right, right, sizeof(right));
    std::memcpy(c.up, up, sizeof(up));
    std::memcpy(c.fwd, fwd, sizeof(fwd));
    c.orientation_ok = true;
    if (ok(pos[0]) && ok(pos[1]) && ok(pos[2]) && std::fabs(pos[0]) < 1e7f && std::fabs(pos[1]) < 1e7f && std::fabs(pos[2]) < 1e7f) {
        c.position_ok = true;
        std::memcpy(c.pos, pos, sizeof(pos));
    }
    return true;
}

namespace {

int64_t on_ngx_camera(const float in_w[16], const float in_p[16]) {
    if (ms_since(g_info.constants_qpc.load()) < 500.0) return 0;
    camera::FrameCam c;
    const int inverted = g_info.dlss_depth_inverted.load();
    if (!decode_camera(in_w, in_p, inverted >= 0 ? inverted : 1, c)) return 0;
    c.qpc = qpc_now();
    c.present = g_warp.present_count();
    g_info.ngx_camera_qpc = c.qpc;
    camera::on_constants(c);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        logf(Log::info,
             "DLSS camera: WorldToView/ViewToClip from %s, vertical FOV %.1f deg, aspect %.3f, position (%g %g %g), forward (%.3f %.3f %.3f), "
             "near %.3f, depth inverted %d",
             "NGX", c.vfov * 57.2958f, c.aspect, c.pos[0], c.pos[1], c.pos[2], c.fwd[0], c.fwd[1], c.fwd[2], c.near_dist, c.inverted);
    return c.qpc;
}

// sl::Constants (Streamline 2.x): BaseStructure (32 bytes), cameraViewToClip +32, clipToPrevClip +224, mvecScale +360, cameraPos +376,
// cameraUp +388, cameraRight +400, cameraFwd +412, cameraNear +424, cameraFar +428, depthInverted (char) +444.
void handle_constants(const void* values, uint32_t index, uint32_t vp) {
    const auto* b = static_cast<const uint8_t*>(values);
    if (!b || !guid_is(b, 0xdcd35ad7, 0x4e4a, 0x4bad, kConstantsD4)) return;
    // The first viewport with constants is the game's main view.
    uint32_t none = ~0u;
    g_main_viewport.compare_exchange_strong(none, vp);
    if (g_main_viewport.load() != vp) return;
    float proj[16], pos[3], up[3], right[3], fwd[3], planes[2];
    char inverted = 2;
    if (!safe_read(b + 32, proj, sizeof(proj)) || !safe_read(b + 376, pos, sizeof(pos)) || !safe_read(b + 388, up, sizeof(up)) ||
        !safe_read(b + 400, right, sizeof(right)) || !safe_read(b + 412, fwd, sizeof(fwd)) || !safe_read(b + 424, planes, sizeof(planes)) ||
        !safe_read(b + 444, &inverted, 1))
        return;
    const auto ok = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e20f; };

    camera::FrameCam c;
    c.qpc = qpc_now();
    c.present = g_warp.present_count();
    c.has_index = true;
    c.index = index;
    if (ok(proj[0]) && ok(proj[5]) && std::fabs(proj[0]) > 0.05f && std::fabs(proj[5]) > 0.05f) {
        c.vfov = 2.0f * std::atan(1.0f / std::fabs(proj[5]));
        c.aspect = std::fabs(proj[5] / proj[0]);
        g_info.constants_index = index;
        g_info.constants_qpc = c.qpc;
    }
    if (inverted == 0 || inverted == 1) {
        c.inverted = inverted;
        g_info.sl_depth_inverted = inverted;
    }
    bool mirrored = false;
    c.depth_ok = linearization(proj, planes[0], planes[1], c.inverted, c.lin_a, c.lin_b, mirrored);
    // Only use 2D, current-to-previous vectors with camera motion, outside a history reset.
    uint8_t flags[3]{};  // cameraMotionIncluded, motionVectors3D, reset
    if (character_protection(g_settings) && c.has_index && c.inverted >= 0 &&
        safe_read(b + 445, flags, sizeof(flags)) && flags[0] == 1 && flags[1] == 0 && flags[2] == 0 &&
        safe_read(b + 224, c.clip_to_prev, sizeof(c.clip_to_prev)) && safe_read(b + 360, c.mv_scale, sizeof(c.mv_scale))) {
        c.motion_ok = true;
        for (float v : c.clip_to_prev) c.motion_ok &= ok(v);
        if (mirrored)  // it takes the matrix's depth, 1 - d: made to take the depth texture's d
            for (int i = 0; i < 4; ++i) {
                c.clip_to_prev[12 + i] += c.clip_to_prev[8 + i];
                c.clip_to_prev[8 + i] = -c.clip_to_prev[8 + i];
            }
        for (float s : c.mv_scale) c.motion_ok &= ok(s) && std::fabs(s) > 1e-8f && std::fabs(s) <= 4.0f;
    }
    if (c.depth_ok) {
        const auto dist = [&](float d) {
            const float w = std::fabs(c.lin_b / (d - c.lin_a));
            return std::isfinite(w) ? w : 3.0e38f;
        };
        c.near_dist = std::min(dist(0.0f), dist(1.0f));
        c.depth_ok = c.near_dist > 0.0f && c.near_dist < 1e6f;
    }
    if (unit(fwd) && unit(right) && unit(up)) {
        // The world's up axis is the one the camera's right vector has (almost) none of.
        // Looking along a world axis it has (almost) none of either, and a slight roll would swap the two: a false cut, so a few pictures without a turn.
        // The axis found before therefore stays until the right vector clearly points along it.
        static std::atomic<int> found{0};
        const float ry = std::fabs(right[1]), rz = std::fabs(right[2]);
        int axis = found.load(std::memory_order_relaxed);
        if (!axis || (axis == 2 ? rz > 0.35f && ry < rz : ry > 0.35f && rz < ry)) {
            axis = std::fabs(ry - rz) < 0.08f ? (std::fabs(up[2]) > std::fabs(up[1]) ? 2 : 1) : (rz < ry ? 2 : 1);
            found.store(axis, std::memory_order_relaxed);
        }
        c.up_axis = axis;
        // Up is the side of that axis the camera's up vector points to (a world may have -y up).
        const float side = up[axis] < 0.0f ? -1.0f : 1.0f;
        c.pitch = std::asin(std::clamp(fwd[axis] * side, -1.0f, 1.0f));
        c.orientation_ok = true;
        std::memcpy(c.fwd, fwd, sizeof(fwd));
        std::memcpy(c.right, right, sizeof(right));
        std::memcpy(c.up, up, sizeof(up));
    }
    if (ok(pos[0]) && ok(pos[1]) && ok(pos[2]) && std::fabs(pos[0]) < 1e7f && std::fabs(pos[1]) < 1e7f && std::fabs(pos[2]) < 1e7f) {
        c.position_ok = true;
        std::memcpy(c.pos, pos, sizeof(pos));
    }
    camera::on_constants(c);

    static std::atomic<int> told{-1};
    if (c.depth_ok && c.vfov > 0.0f && told.exchange(int(mirrored)) != int(mirrored))
        logf(Log::info, "Streamline camera: the projection has near at %d, the depth texture at %d%s", mirrored == (c.inverted == 1) ? 0 : 1, c.inverted == 1 ? 1 : 0,
             mirrored ? ": its depth is turned round" : "");
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) == 0) {
        logf(Log::info,
             "Streamline camera: %s, vertical FOV %.1f deg, aspect %.3f, depth inverted %d, depth -> distance %s (|%g / (d - %g)|, near %g), "
             "position %s (%g %g %g), forward %s (%.3f %.3f %.3f), viewport %u",
             c.has_index ? "with frame tokens" : "no frame tokens", c.vfov * 57.2958f, c.aspect, c.inverted, c.depth_ok ? "known" : "unknown",
             c.lin_b, c.lin_a, c.near_dist, c.position_ok ? "valid" : "invalid", pos[0], pos[1], pos[2], c.orientation_ok ? "valid" : "invalid",
             fwd[0], fwd[1], fwd[2], vp);
        logf(Log::info, "Streamline camera: projection rows [%g %g %g %g] [%g %g %g %g] [%g %g %g %g] [%g %g %g %g], near %g, far %g", proj[0],
             proj[1], proj[2], proj[3], proj[4], proj[5], proj[6], proj[7], proj[8], proj[9], proj[10], proj[11], proj[12], proj[13], proj[14],
             proj[15], planes[0], planes[1]);
    }
}

void on_tags(const void* tags, uint32_t count, void* cmd, bool has_index, uint32_t index) {
    if (!g_settings.enabled) return;
    handle_tags(tags, count, cmd, has_index, index);
}
void on_constants(const void* values, uint32_t index, uint32_t viewport) {
    if (g_settings.enabled) handle_constants(values, index, viewport);
}

// ----------------------------------------------------------------------------------------------------
// NVIDIA Reflex markers (nvapi64.dll)
// ----------------------------------------------------------------------------------------------------

struct NvMarkerParams {  // NV_LATENCY_MARKER_PARAMS_V1 (nvapi.h)
    uint32_t version;
    uint32_t pad0;
    uint64_t frame_id;
    uint32_t marker_type;
    uint32_t pad1;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};
static_assert(sizeof(NvMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS layout");
constexpr uint32_t kNvSetLatencyMarkerId = 0xD9984C05u;  // NvAPI_D3D_SetLatencyMarker (nvapi_interface.h)
enum : uint32_t { kSimulationStart = 0, kPresentStart = 4, kInputSample = 6, kShownStart = 11, kShownEnd = 12 };  // the last two: OUT_OF_BAND_PRESENT_START and _END

struct NvAsyncMarkerParams {  // NV_ASYNC_FRAME_MARKER_PARAMS_V1 (nvapi.h)
    uint32_t version;
    uint32_t pad0;
    uint64_t frame_id;
    uint32_t marker_type;
    uint32_t pad1;
    uint64_t present_frame_id;
    uint32_t vendor_internal;
    uint8_t rsvd[60];
};
static_assert(sizeof(NvAsyncMarkerParams) == 96, "NV_ASYNC_FRAME_MARKER_PARAMS layout");
constexpr uint32_t kNvSetAsyncFrameMarkerId = 0x13C98F73u;  // NvAPI_D3D12_SetAsyncFrameMarker

using PfnSetMarker = int (*)(IUnknown*, NvMarkerParams*);
PfnSetMarker g_marker_orig = nullptr;
using PfnSetAsyncMarker = int (*)(IUnknown*, NvAsyncMarkerParams*);
PfnSetAsyncMarker g_async_orig = nullptr;

struct FrameRef {
    std::atomic<uint64_t> seq{0};
    std::atomic<uint64_t> frame{0};
    std::atomic<int64_t> x{0}, y{0}, qpc{0};
};
std::mutex g_refs_write_mutex;
FrameRef g_refs[64];
std::mutex g_present_mutex;
uint64_t g_present_frame = 0;
int64_t g_present_qpc = 0;
std::atomic<bool> g_input_markers{false};  // the game sends SIMULATION_START / INPUT_SAMPLE
thread_local uint64_t t_present_frame = 0;  // the newest PRESENT_START set on this thread
thread_local int64_t t_present_qpc = 0;
// The game's frame of the picture this thread is showing now, 0 outside of that. Streamline tells the driver for every picture of frame generation, on the thread that
// presents it. The game's own PRESENT_START is not enough: with the graphics card at its limit the game sends the next frame's before the last picture of this one is on
// the screen, at 6x for seconds at a time, and then every picture counts as the one after it.
thread_local uint64_t t_shown_frame = 0;

bool frame_started(uint64_t frame) {
    const FrameRef& r = g_refs[frame % 64];
    for (int tries = 0; tries < 4; ++tries) {
        const uint64_t s1 = r.seq.load(std::memory_order_acquire);
        if (s1 & 1) continue;
        const uint64_t f = r.frame.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (r.seq.load(std::memory_order_acquire) == s1) return f == frame;
    }
    return false;
}

// Streamline's markers carry its frame tokens, the numbers every camera and picture here is looked up by. A game that has NVIDIA Reflex of its own while HSF
// brings Streamline in sends a second set, numbered its own way, into the same NvAPI calls; their entries in g_refs push out Streamline's (both rings of 64
// share the slots). Once Streamline's own markers come, the rest are left out.
std::atomic<bool> g_sl_markers{false};

bool from_streamline(void* return_address) {
    static thread_local HMODULE last = nullptr;
    static thread_local bool last_sl = false;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(return_address), &module) || !module)
        return false;
    if (module == last) return last_sl;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    last = module;
    last_sl = _wcsnicmp(name, L"sl.", 3) == 0;
    return last_sl;
}

void on_marker(uint32_t type, uint64_t frame, bool streamline) {
    if (!g_settings.enabled) return;
    if (streamline) {
        if (!g_sl_markers.exchange(true)) logf(Log::info, "the Reflex markers come from Streamline: markers from anywhere else (the game's own Reflex, another add-on) are left out from now on");
    } else if (g_sl_markers.load(std::memory_order_relaxed)) {
        g_info.foreign_input_markers.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // RTSS sends markers of its own for every picture shown, generated ones too, numbered from "RTSS" in the upper half. Streamline's frame tokens have 32 bits.
    if (frame >> 32) {
        if (type == kPresentStart) ++g_info.foreign_present_markers;
        return;
    }
    if (type == kSimulationStart || type == kInputSample) {
        // (INPUT_SAMPLE comes after SIMULATION_START of the same frame and replaces it)
        g_input_markers = true;
        int64_t x, y;
        g_input.read(x, y);
        std::lock_guard<std::mutex> lock(g_refs_write_mutex);
        FrameRef& r = g_refs[frame % 64];
        const uint64_t seq = r.seq.load(std::memory_order_relaxed);
        r.seq.store(seq + 1, std::memory_order_release);
        r.frame.store(frame, std::memory_order_relaxed);
        r.x.store(x, std::memory_order_relaxed);
        r.y.store(y, std::memory_order_relaxed);
        r.qpc.store(qpc_now(), std::memory_order_relaxed);
        r.seq.store(seq + 2, std::memory_order_release);
    } else if (type == kPresentStart) {
        // A present of no frame the game started is another swap chain's.
        if (g_input_markers.load() && !frame_started(frame)) {
            ++g_info.foreign_present_markers;
            return;
        }
        t_present_frame = frame;
        t_present_qpc = qpc_now();
        std::lock_guard<std::mutex> lock(g_present_mutex);
        // A late marker on another worker must not move the shared frame backwards.
        if (ms_since(g_present_qpc) <= 100.0 && int32_t(uint32_t(frame) - uint32_t(g_present_frame)) < 0) return;
        g_present_frame = frame;
        g_present_qpc = t_present_qpc;
    }
}

// An FG worker's thread-local marker can belong to an earlier group of pictures.
uint64_t presented_frame(bool frame_generation) {
    if (frame_generation && t_shown_frame && (!g_input_markers.load() || frame_started(t_shown_frame))) return t_shown_frame;
    if (!frame_generation && t_present_frame && ms_since(t_present_qpc) <= 100.0 &&
        (!g_input_markers.load() || frame_started(t_present_frame)))
        return t_present_frame;
    std::lock_guard<std::mutex> lock(g_present_mutex);
    return ms_since(g_present_qpc) <= 100.0 ? g_present_frame : 0;
}

template <typename Params>
bool read_marker(const Params* p, uint32_t& version, uint32_t& type, uint64_t& frame) {
    __try {
        version = p->version;
        type = p->marker_type;
        frame = p->frame_id;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int hk_set_marker(IUnknown* device, NvMarkerParams* params) {
    uint32_t version = 0, type = 0;
    uint64_t frame = 0;
    if (params && read_marker(params, version, type, frame) && (version >> 16) == 1 && (version & 0xFFFF) >= 24) on_marker(type, frame, from_streamline(_ReturnAddress()));
    return g_marker_orig(device, params);
}

int hk_set_async_marker(IUnknown* queue, NvAsyncMarkerParams* params) {
    uint32_t version = 0, type = 0;
    uint64_t frame = 0;
    if (params && read_marker(params, version, type, frame) && (version >> 16) == 1 && !(frame >> 32)) {
        if (type == kShownStart) {
            t_shown_frame = frame;
            g_info.shown_markers.fetch_add(1, std::memory_order_relaxed);
            g_info.shown_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        } else if (type == kShownEnd) {
            t_shown_frame = 0;
        }
    }
    return g_async_orig(queue, params);
}

hsf::hookpatch::HookSet g_marker_hooks;
bool g_marker_tried = false;

void install_markers() {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    if (!nvapi) return;
    g_marker_tried = true;
    auto query = reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
    void* fn = query ? query(kNvSetLatencyMarkerId) : nullptr;
    const bool in = fn && g_marker_hooks.Add("NvAPI_D3D_SetLatencyMarker", fn, reinterpret_cast<void*>(&hk_set_marker), reinterpret_cast<void**>(&g_marker_orig),
                                             [](const char* text) { logf(Log::info, "%s", text); });
    g_info.marker_hooked = in;
    // Not in every driver and not sent by every Streamline: the game's markers do without it.
    if (void* async = in ? query(kNvSetAsyncFrameMarkerId) : nullptr)
        g_marker_hooks.Add("NvAPI_D3D12_SetAsyncFrameMarker", async, reinterpret_cast<void*>(&hk_set_async_marker), reinterpret_cast<void**>(&g_async_orig),
                           [](const char* text) { logf(Log::info, "%s", text); });
    logf(in ? Log::info : Log::error, in ? "the game's Reflex markers are read" : "the game's Reflex markers cannot be read: generated pictures cannot be told apart, so they are not warped");
}

constexpr hsf::ngx::Watch kNgxWatch{&before_evaluate, &after_evaluate};
constexpr hsf::slgame::GameWatch kGameWatch{&on_tags, &on_constants};

}  // namespace

void remember_features() { hsf::ngx::SetCreated(&on_created); }

void start() {
    hsf::ngx::SetWatch(&kNgxWatch);
    hsf::slgame::SetGameWatch(&kGameWatch);
}

void stop() {
    hsf::ngx::SetWatch(nullptr);
    hsf::slgame::SetGameWatch(nullptr);
    g_marker_hooks.RemoveAll(nullptr);
}

// DLSS 5 helper (idea from chasmlol's reflex2-framewarp-reshade ngx_compat.cpp, MIT): once NVIDIA's DLSS feature libraries are loaded, they
// stay loaded until the game exits. Another DLSS add-on (RenoDX's DLSS) can release and make its features again at start-up; NGX then
// unloads and reloads these libraries, and a hook or a Frame Warp call into the old copy crashes. Pinning costs only their memory.
void keep_ngx_loaded() {
    static const wchar_t* const names[] = {L"nvngx_dlss.dll", L"nvngx_dlssd.dll", L"nvngx_dlssg.dll", L"nvngx_latewarp.dll"};
    static bool kept[std::size(names)] = {};
    for (size_t i = 0; i < std::size(names); ++i) {
        if (kept[i]) continue;
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, names[i], &module) || !module) continue;
        kept[i] = true;
        wchar_t path[MAX_PATH] = L"";
        GetModuleFileNameW(module, path, MAX_PATH);
        logf(Log::info, "DLSS 5 helper: %ls stays loaded until the game exits (%ls)", names[i], path);
    }
}

void poll() {
    static int64_t last = 0;
    if (ms_since(last) < 500.0) return;
    last = qpc_now();
    if (g_settings.keep_ngx_loaded) keep_ngx_loaded();
    if (!g_api_ready) find_ngx();
    if (!g_marker_tried) install_markers();
}

const NgxApi* ngx() { return g_api_ready ? &g_api : nullptr; }

std::recursive_mutex& ngx_mutex() { return hsf::ngx::CallMutex(); }

int NgxApi::create(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) const {
    if (front) {
        hsf::ngx::OwnCall own;  // HSF's hook takes ngx_mutex inside, after every other add-on's lock
        return create_feature(list, feature, params, out);
    }
    std::lock_guard<std::recursive_mutex> lock(ngx_mutex());
    return create_feature(list, feature, params, out);
}

int NgxApi::evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) const {
    if (front) {
        hsf::ngx::OwnCall own;
        return evaluate_feature(list, handle, params, nullptr);
    }
    std::lock_guard<std::recursive_mutex> lock(ngx_mutex());
    return evaluate_feature(list, handle, params, nullptr);
}

bool frame_ref(uint32_t index, int64_t& acc_x, int64_t& acc_y, int64_t& qpc) {
    for (const FrameRef& r : g_refs) {
        for (int tries = 0; tries < 4; ++tries) {
            const uint64_t s1 = r.seq.load(std::memory_order_acquire);
            if (s1 & 1) continue;
            const uint64_t f = r.frame.load(std::memory_order_relaxed);
            const int64_t t = r.qpc.load(std::memory_order_relaxed);
            const int64_t x = r.x.load(std::memory_order_relaxed);
            const int64_t y = r.y.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (r.seq.load(std::memory_order_acquire) != s1) continue;
            if (!f || uint32_t(f) != index) break;
            if (ms_since(t) > 500.0) return false;
            acc_x = x;
            acc_y = y;
            qpc = t;
            return true;
        }
    }
    return false;
}

uint64_t game_frame() {
    if (ms_since(g_info.tagged_qpc.load(std::memory_order_relaxed)) < 1000.0) return g_info.tagged_index.load(std::memory_order_relaxed);
    const uint64_t presented = presented_frame(true);
    if (!presented) return g_warp.present_count();
    // A game that tags no depth (AC Shadows) still sends the camera of the frame it draws. With the graphics card at its limit that frame is two or more ahead
    // of the one on the screen, and "the next one" gives a HUD-less copy the number of the wrong frame.
    if (ms_since(g_info.constants_qpc.load(std::memory_order_relaxed)) < 1000.0) {
        const uint32_t drawn = g_info.constants_index.load(std::memory_order_relaxed);
        const int32_t ahead = int32_t(drawn - uint32_t(presented));
        if (ahead >= 1 && ahead <= 6) return drawn;
    }
    return presented + 1;
}

bool picture_named() { return t_shown_frame != 0; }

bool present_frame(uint32_t& index, bool frame_generation) {
    const uint64_t f = presented_frame(frame_generation);
    if (!f) return false;
    index = uint32_t(f);
    return true;
}

}  // namespace hsf::reflex2::hooks
