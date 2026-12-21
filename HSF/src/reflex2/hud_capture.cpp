// See hud_capture.h. Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, HSF/third_party/reflex2warp/LICENSE); the layout and names are kept close to the original.
#include "hud_capture.h"

#include "common.h"
#include "feed.h"
#include "settings.h"
#include "warp.h"

#include <d3d12.h>

#include <reshade.hpp>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace hsf::reflex2::hud {

namespace {

using namespace reshade::api;

// Textures that end up on the screen, as indices into g_targets:
constexpr int kRealBuffers = 8;   // [0, 8) the swap chain's back buffers
constexpr int kBackBuffers = 16;  // [8, 16) what the game takes for its back buffers: Streamline hands out its own textures while frame generation is on
constexpr int kFinals = 4;        // [16, 20) game textures copied onto the back buffer
constexpr int kComposites = 4;    // [20, 24) back-buffer-sized textures of the back buffer's format that receive a full-screen picture
constexpr int kFinalBase = kBackBuffers;
constexpr int kCompositeBase = kBackBuffers + kFinals;
constexpr int kTargets = kCompositeBase + kComposites;
constexpr uint64_t kNever = ~0ull;
constexpr uint32_t kSpecialUsage = 0x80000000u;  // resource_usage::general and the states built on it
constexpr uint64_t kTraceFrames = 2;
constexpr uint64_t kTraceBudget = 1500;

struct Target {
    std::atomic<uint64_t> res{0};                  // ID3D12Resource*
    std::atomic<uint64_t> scene_frame{kNever};     // frame in which the full picture was written into it
    std::atomic<uint64_t> scene_pipeline{0};       // pipeline of that full-screen draw (0 = a copy or compute shaders)
    std::atomic<uint64_t> captured_frame{kNever};  // frame in which it was copied before the HUD
    std::atomic<uint64_t> seen_frame{0};           // finals: last frame it was copied onto the back buffer
    std::atomic<bool> drawn_full_screen{false};    // finals: has ever received a full-screen opaque draw
    std::atomic<bool> before_pass{false};          // this frame's copy was made as a render pass began
};
Target g_targets[kTargets];
std::atomic<uint32_t> g_bb_w{0}, g_bb_h{0}, g_bb_format{0};
std::atomic<bool> g_active{false};

// What matters about a graphics pipeline: blending of render target 0 and depth testing.
enum : uint8_t {
    kBlendOff = 0,    // overwrites
    kBlendAlpha = 1,  // src alpha (or one) * src + (1 - src alpha) * dst: how HUDs are drawn
    kBlendOther = 2,
    kBlendMask = 0x03,
    kDepthTest = 0x04,
    kKnown = 0x80,
};
struct PipeInfo {
    uint8_t info = 0;
    uint64_t shader = 0;  // its pixel shader's code, hashed: the same in every session, unlike the handle
};
std::shared_mutex g_pipe_mutex;
std::unordered_map<uint64_t, PipeInfo> g_pipes;

std::atomic<uint64_t> g_captures_bb{0}, g_captures_final{0}, g_captures_compute{0}, g_captures_layer{0}, g_captures_merge{0}, g_invalidated{0};

// The draws that put a HUD onto the picture, by their pipeline. Some games (AC Shadows) blend the whole HUD onto the finished picture and then draw that picture full screen into the
// back buffer. Only that last draw tells which blended draw it was, so it is learned in one frame and copied before in the next ones. Such a game has many cleared screen-sized textures,
// recorded by several threads, which look like a HUD's layer (watch_layer): those are passed over once this is known.
constexpr int kMerges = 4;
std::atomic<uint64_t> g_merges[kMerges];
std::atomic<uint64_t> g_merge_seen{kNever};  // frame of the last one
// The same in the game's own colours (an HDR picture the last pass to the screen converts): the pipeline of the HUD's first blended draw onto it.
std::atomic<uint64_t> g_foreign_tex{0};        // the picture in another format that the last pass converts onto the screen
std::atomic<uint64_t> g_captures_foreign{0};
// What hud_start.h goes by now, for the recording threads: the groups the picture is not copied before.
constexpr int kRuledOut = 32;
std::atomic<uint64_t> g_ruled_out[kRuledOut];
// For the log: last passes that read the picture, those with draws of this list on it before, copies before the first group, copies thrown away for a later one.
std::atomic<uint32_t> g_passes{0}, g_passes_grouped{0}, g_start_copies{0}, g_stepped_over{0}, g_last_groups{0}, g_drawn_over{0};
constexpr uint64_t kMergeFresh = 60;

// Screen-sized textures cleared to transparent black: the game draws its HUD into such a layer, then merges it with the finished picture.
struct Layer {
    std::atomic<uint64_t> res{0};
    std::atomic<uint64_t> frame{kNever};  // when it was last cleared
};
constexpr int kLayers = 8;
Layer g_layers[kLayers];

// Trace.
std::atomic<uint64_t> g_trace_from{kNever}, g_trace_to{0};
std::atomic<uint64_t> g_trace_lines{0};

// Per thread: the command list being recorded and its relevant state.
struct ListState {
    command_list* cmd = nullptr;
    uint64_t bound = 0;  // the actual binding, independent of the shared final-texture cache
    int target = -1;     // render target 0 as an index into g_targets
    uint64_t cand = 0;   // render target 0 when it could become a composite
    bool dsv = false;
    bool in_pass = false;
    uint64_t pipeline = 0;
    uint8_t info = 0;
    uint64_t shader = 0;
    // The draws on the picture in the game's own colours since it was last drawn over, in groups of one shader and blending (hud_start.h): the last of them, in a ring.
    uint64_t group_res = 0, group_last = 0;
    uint32_t group_n = 0;
    bool start_done = false;  // this frame's copy before the HUD is made
    uint64_t groups[HudStart::kGroups];
    // A HUD layer merged with the picture: both were drawn into and are now read, on this list.
    uint64_t layer = 0, picture = 0;
    uint32_t picture_state = 0;
    // The picture being drawn into: its first alpha-blended draw since it became a render target or was last redrawn, and (once it is read) what is learned from it.
    uint64_t merge_res = 0, merge_pipeline = 0;
    bool merge_in_pass = false;
    uint64_t read_res = 0, read_pipeline = 0;
    // The same for a screen-sized picture in another format than the back buffer's (Warp::capture_foreign).
    uint64_t other = 0, fmerge_res = 0, fmerge_pipeline = 0, fread_res = 0, fread_pipeline = 0;
    uint32_t fread_state = 0;
    // Trace: draws into one screen-sized render target, written as one line.
    uint64_t run_res = 0, run_frame = 0, run_pipeline = 0;
    uint32_t run_draws = 0, run_full = 0, run_alpha = 0, run_depth = 0, run_unknown = 0, run_full_alpha = 0;
    // Alpha-blended draws into render target `alpha_target` in game frame `alpha_frame` since the picture was last drawn (Warp::copy_skip).
    int alpha_target = -1;
    uint64_t alpha_frame = 0;
    uint32_t alpha_count = 0;
    char run_name[96] = "";
    bool trace_dispatches = false;  // this list changed a screen-sized texture: its dispatches are traced
};
thread_local ListState t_list;

bool tracing(uint64_t frame) {
    const uint64_t from = g_trace_from.load(std::memory_order_relaxed);
    return from != kNever && frame >= from && frame < g_trace_to.load(std::memory_order_relaxed);
}

void trace_line(uint64_t frame, const char* fmt, ...) {
    const uint64_t n = ++g_trace_lines;
    if (n > kTraceBudget) return;
    char text[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    logf(Log::info, "trace frame %llu thread %lu: %s", static_cast<unsigned long long>(frame), GetCurrentThreadId(), text);
}

void flush_run(ListState& s) {
    if (!s.run_res) return;
    if (s.run_draws)
        trace_line(s.run_frame, "%u draw(s) into %s: %u full-screen opaque, %u alpha-blended (%u of them full-screen), %u depth-tested, %u unknown pipeline (first pipeline %llx)",
                   s.run_draws, s.run_name, s.run_full, s.run_alpha, s.run_full_alpha, s.run_depth, s.run_unknown,
                   static_cast<unsigned long long>(s.run_pipeline));
    s.run_draws = s.run_full = s.run_alpha = s.run_depth = s.run_unknown = s.run_full_alpha = 0;
}

ListState& list_state(command_list* cmd) {
    if (t_list.cmd != cmd) {
        flush_run(t_list);
        t_list = ListState{};
        t_list.cmd = cmd;
    }
    return t_list;
}

bool watching() { return g_active.load(std::memory_order_relaxed) && g_settings.enabled && !t_own_commands; }
bool patterns_on() { return g_settings.hud_enable && g_settings.hud_patterns; }

int find_target(uint64_t res) {
    if (!res) return -1;
    for (int i = 0; i < kTargets; ++i)
        if (g_targets[i].res.load(std::memory_order_relaxed) == res) return i;
    return -1;
}

void reset_target(Target& t, uint64_t res) {
    t.res = res;
    t.scene_frame = kNever;
    t.scene_pipeline = 0;
    t.captured_frame = kNever;
    t.seen_frame = 0;
    t.drawn_full_screen = false;
    t.before_pass = false;
}

bool screen_sized(const resource_desc& d) {
    return d.type == resource_type::texture_2d && d.texture.width == g_bb_w.load() && d.texture.height == g_bb_h.load();
}

// "back buffer 1 (2560x1600, format 24)" for the trace.
void describe(char* out, size_t size, device* dev, uint64_t res) {
    const int ti = find_target(res);
    int n;
    if (ti >= 0 && ti < kFinalBase)
        n = std::snprintf(out, size, "back buffer %d", ti);
    else if (ti >= kFinalBase && ti < kCompositeBase)
        n = std::snprintf(out, size, "final texture %llx", static_cast<unsigned long long>(res));
    else if (ti >= kCompositeBase)
        n = std::snprintf(out, size, "picture texture %llx", static_cast<unsigned long long>(res));
    else
        n = std::snprintf(out, size, "texture %llx", static_cast<unsigned long long>(res));
    if (dev && res && n > 0 && size_t(n) < size) {
        const resource_desc d = dev->get_resource_desc(resource{res});
        if (d.type == resource_type::texture_2d)
            std::snprintf(out + n, size - size_t(n), " (%ux%u, format %u)", d.texture.width, d.texture.height, unsigned(d.texture.format));
    }
}

// The trace covers the back buffers and textures of their size.
bool traced_resource(device* dev, uint64_t res) {
    if (!res) return false;
    if (find_target(res) >= 0) return true;
    return dev && screen_sized(dev->get_resource_desc(resource{res}));
}

uint8_t describe_pipeline(uint32_t count, const pipeline_subobject* subobjects) {
    const blend_desc* blend = nullptr;
    const depth_stencil_desc* depth = nullptr;
    bool graphics = false;
    for (uint32_t i = 0; i < count; ++i) {
        switch (subobjects[i].type) {
            case pipeline_subobject_type::blend_state: blend = static_cast<const blend_desc*>(subobjects[i].data); break;
            case pipeline_subobject_type::depth_stencil_state: depth = static_cast<const depth_stencil_desc*>(subobjects[i].data); break;
            case pipeline_subobject_type::vertex_shader:
            case pipeline_subobject_type::pixel_shader:
            case pipeline_subobject_type::mesh_shader: graphics = true; break;
            default: break;
        }
    }
    if (!graphics) return 0;
    uint8_t info = kKnown;
    if (depth && depth->depth_enable) info |= kDepthTest;
    if (blend && blend->render_target_write_mask[0] == 0) {
        info |= kBlendOther;  // writes no colour
    } else if (blend && blend->blend_enable[0]) {
        const blend_factor src = blend->source_color_blend_factor[0];
        const blend_factor dst = blend->dest_color_blend_factor[0];
        if (src == blend_factor::one && dst == blend_factor::zero && blend->color_blend_op[0] == blend_op::add) {
            // enabled, but overwrites
        } else {
            const bool alpha = (src == blend_factor::source_alpha || src == blend_factor::one) && dst == blend_factor::one_minus_source_alpha;
            info |= alpha ? kBlendAlpha : kBlendOther;
        }
    }
    return info;
}

bool known_merge(uint64_t pipeline) {
    if (!pipeline) return false;
    for (const auto& m : g_merges)
        if (m.load(std::memory_order_relaxed) == pipeline) return true;
    return false;
}

// Other finders keep off while the merging draw is there.
bool merge_rules(uint64_t frame) {
    const uint64_t seen = g_merge_seen.load(std::memory_order_relaxed);
    return seen != kNever && frame <= seen + kMergeFresh && !g_warp.given_up(HudSource::pattern_merge);
}

// A full-screen draw into the back buffer: the picture read for it is the one that reaches the screen, and what was blended onto it last is the HUD.
void learn_merge(ListState& s, uint64_t frame) {
    const uint64_t pipeline = s.read_pipeline, res = s.read_res;
    s.read_pipeline = s.read_res = 0;
    if (!pipeline) return;
    g_merge_seen = frame;
    if (known_merge(pipeline)) return;
    static std::atomic<uint32_t> next{0};
    const uint32_t n = next++;
    g_merges[n % kMerges] = pipeline;
    if (n < 8)
        logf(Log::info, "HUD: the game blends it onto the picture (texture %llx, pipeline %llx) before the last draw to the screen%s", static_cast<unsigned long long>(res),
             static_cast<unsigned long long>(pipeline), s.merge_in_pass ? "; inside a render pass, where nothing can be copied" : ": copied before that from now on");
}

// The frame's groups of draws on the picture go to the finder, and its answer comes back for the next frames.
void tell_groups(ListState& s) {
    const uint32_t n = s.group_n;
    s.group_n = 0;
    s.group_last = 0;
    if (!n || !g_settings.hud_finder) return;
    ++g_passes_grouped;
    g_last_groups = n;
    uint64_t groups[HudStart::kGroups];
    const uint32_t kept = std::min<uint32_t>(n, HudStart::kGroups);
    for (uint32_t i = 0; i < kept; ++i) groups[i] = s.groups[(n - kept + i) % HudStart::kGroups];
    uint64_t keys[kRuledOut] = {};
    std::lock_guard<std::mutex> lock(g_start_mutex);
    g_start.Frame(groups, int(kept));
    g_start.RuledOut(keys, kRuledOut);
    for (int i = 0; i < kRuledOut; ++i) g_ruled_out[i].store(keys[i], std::memory_order_relaxed);
}

// A draw on the picture in the game's own colours: it is copied before the first group of draws that is not ruled out (hud_start.h).
void note_group(command_list* cmd, ListState& s, bool overwrites, uint64_t frame) {
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    if (s.group_res != s.other) {
        s.group_res = s.other;
        s.group_n = 0;
        s.group_last = 0;
        s.start_done = false;
    }
    if (overwrites) {  // what came before is gone, the copy with it
        if (s.start_done) {
            g_warp.cancel_foreign(list);
            ++g_drawn_over;
        }
        s.group_n = 0;
        s.group_last = 0;
        s.start_done = false;
        return;
    }
    const uint64_t base = (s.shader ? s.shader : s.pipeline) * 31 + s.info;
    if (base == s.group_last) return;
    s.group_last = base;
    // The same shader may draw an effect first and a HUD piece later: its first, second and third group are places of their own.
    uint64_t key = base ? base : 1;
    const uint32_t kept = std::min<uint32_t>(s.group_n, HudStart::kGroups);
    for (int again = 0; again < 3; ++again) {
        bool there = false;
        for (uint32_t i = 0; i < kept && !there; ++i) there = s.groups[i] == key;
        if (!there) break;
        key = key * 0x9E3779B97F4A7C15ull + 1;
    }
    s.groups[s.group_n++ % HudStart::kGroups] = key;
    for (const auto& k : g_ruled_out) {
        const uint64_t v = k.load(std::memory_order_relaxed);
        if (!v) break;
        if (v != key) continue;
        if (s.start_done) {
            g_warp.cancel_foreign(list);
            ++g_stepped_over;
        }
        s.start_done = false;
        return;
    }
    if (s.start_done || s.in_pass || !list) return;
    if (!g_warp.capture_foreign(list, reinterpret_cast<ID3D12Resource*>(s.other), D3D12_RESOURCE_STATE_RENDER_TARGET, frame, false, key)) return;
    s.start_done = true;
    ++g_start_copies;
    if (tracing(frame)) trace_line(frame, "HUD-less copy of texture %llx (before the group %016llx)", static_cast<unsigned long long>(s.other), static_cast<unsigned long long>(key));
}

// A full-screen draw into the back buffer that reads a picture in another format (2026-12-20, RE Village: R11G11B10): what was blended onto that
// picture last is the HUD. Its copy before the HUD (watch_foreign) gets its pair here, right before this pass changes the colours.
// 2026-12-20 second try: the game keeps drawing effects onto that picture after its first alpha-blended draws, so only the last run of
// alpha-blended draws counts (on_draw_any drops the pair when anything else draws on the picture after it). Learnt by texture, not pipeline:
// the first alpha-blended draw changes with what is on screen.
void learn_foreign(command_list* cmd, ListState& s, uint64_t frame) {
    const uint64_t pipeline = s.fread_pipeline, res = s.fread_res;
    const uint32_t state = s.fread_state;
    s.fread_pipeline = s.fread_res = 0;
    if (!res) return;
    if (g_foreign_tex.load() != res) {
        if (!pipeline) return;  // no alpha-blended draws came last: not known to hold a HUD
        g_foreign_tex = res;
        static std::atomic<uint32_t> next{0};
        if (next++ < 8)
            logf(Log::info, "HUD: the game blends it onto a picture in its own colours (texture %llx, pipeline %llx), then converts that picture onto the screen%s",
                 static_cast<unsigned long long>(res), static_cast<unsigned long long>(pipeline),
                 s.in_pass ? "; inside a render pass, where nothing can be copied" : ": copied before the HUD and before the conversion from now on");
        return;
    }
    ++g_passes;
    tell_groups(s);
    if (g_settings.hud_finder) g_merge_seen = frame;  // the other finders keep off, a hidden HUD included
    if (s.in_pass) return;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    s.start_done = false;
    if (list && g_warp.capture_foreign(list, reinterpret_cast<ID3D12Resource*>(res), state, frame, true)) {
        g_merge_seen = frame;  // the other finders keep off
        ++g_captures_foreign;
        if (tracing(frame)) trace_line(frame, "copy of texture %llx with the HUD (before the last pass converts its colours)", static_cast<unsigned long long>(res));
    }
}

// An alpha-blended draw into a picture in another format than the back buffer's.
void watch_foreign(command_list* cmd, ListState& s, uint64_t res, uint64_t frame) {
    if (s.fmerge_res == res) return;  // not the first one of this run
    s.fmerge_res = res;
    s.fmerge_pipeline = s.pipeline;
    if (res != g_foreign_tex.load()) return;
    if (g_settings.hud_finder) return;  // note_group makes the copy
    auto* list = s.in_pass ? nullptr : reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    if (!list || !g_warp.capture_foreign(list, reinterpret_cast<ID3D12Resource*>(res), D3D12_RESOURCE_STATE_RENDER_TARGET, frame, false)) {
        return;
    }
    if (tracing(frame)) trace_line(frame, "HUD-less copy of texture %llx in the game's own colours (before the draw that puts the HUD onto it)",
                                   static_cast<unsigned long long>(res));
}

// An alpha-blended draw into a picture texture (a render target now).
void watch_merge(command_list* cmd, ListState& s, uint64_t res, uint64_t frame) {
    if (s.merge_res == res) return;  // not the first one
    s.merge_res = res;
    s.merge_pipeline = s.pipeline;
    s.merge_in_pass = s.in_pass;
    if (s.in_pass || !known_merge(s.pipeline) || !g_warp.wants_capture(HudSource::pattern_merge)) return;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    if (!list || !g_warp.capture_hud_free(list, reinterpret_cast<ID3D12Resource*>(res), D3D12_RESOURCE_STATE_RENDER_TARGET, HudSource::pattern_merge, frame)) return;
    ++g_captures_merge;
    if (tracing(frame)) trace_line(frame, "HUD-less copy of texture %llx (before the draw that puts the HUD onto it)", static_cast<unsigned long long>(res));
}

// Copies target `ti` (in D3D12 state `state`) as this frame's HUD-less picture.
bool capture(command_list* cmd, int ti, uint32_t state, uint64_t frame, bool before_compute) {
    Target& t = g_targets[ti];
    const HudSource source = ti < kFinalBase ? HudSource::pattern_backbuffer : HudSource::pattern_final;
    if (merge_rules(frame) || !g_warp.wants_capture(source)) return false;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    auto* res = reinterpret_cast<ID3D12Resource*>(t.res.load());
    if (!list || !res || !g_warp.capture_hud_free(list, res, state, source, frame)) return false;
    t.captured_frame = frame;
    t.before_pass = false;
    if (before_compute)
        ++g_captures_compute;
    else
        ++(ti < kFinalBase ? g_captures_bb : g_captures_final);
    if (tracing(frame)) {
        char name[128];
        describe(name, sizeof(name), cmd->get_device(), t.res.load());
        trace_line(frame, "HUD-less copy of %s (%s)", name, before_compute ? "before compute shaders change it" : "before an alpha-blended draw");
    }
    return true;
}

// A HUD layer needs an alpha channel: its see-through parts tell the merge where the picture shows. A texture without one cleared to black is
// a scene buffer (2026-12-20, RE Village: an R11G11B10 lighting buffer was taken for the HUD layer and a G-buffer texture for the picture, so the
// HUD-less copy differed in all of the screen).
bool has_alpha(format f) {
    switch (format_to_typeless(f)) {
        case format::r8g8b8a8_typeless:
        case format::b8g8r8a8_typeless:
        case format::r10g10b10a2_typeless:
        case format::r16g16b16a16_typeless:
        case format::r32g32b32a32_typeless:
            return true;
        default:
            return f == format::b5g5r5a1_unorm || f == format::b4g4r4a4_unorm;
    }
}

// `res` was cleared. Only transparent black makes a HUD layer.
void note_clear(device* dev, uint64_t res, const float* color, uint64_t frame) {
    if (!res || !color || color[0] != 0.0f || color[1] != 0.0f || color[2] != 0.0f || color[3] != 0.0f) return;
    const resource_desc d = dev->get_resource_desc(resource{res});
    if (!screen_sized(d) || !has_alpha(d.texture.format)) return;
    int slot = 0;
    for (int i = 0; i < kLayers; ++i) {
        if (g_layers[i].res.load() == res) {
            slot = i;
            break;
        }
        const uint64_t f = g_layers[i].frame.load(), oldest = g_layers[slot].frame.load();
        if (f == kNever ? oldest != kNever : oldest != kNever && f < oldest) slot = i;
    }
    g_layers[slot].frame = kNever;
    g_layers[slot].res = res;
    g_layers[slot].frame = frame;
}

bool is_layer(uint64_t res, uint64_t frame) {
    for (const Layer& l : g_layers)
        if (l.res.load() == res) {
            const uint64_t f = l.frame.load();
            return f != kNever && f <= frame && f + 1 >= frame;
        }
    return false;
}

// A barrier on a screen-sized texture. Once a HUD layer and the picture have both been drawn and are about to be read, the picture is copied. A later pair in
// the same frame replaces the copy: the last one is what reaches the screen.
void watch_layer(command_list* cmd, ListState& s, uint64_t res, uint32_t before, uint32_t after, uint64_t frame) {
    constexpr uint32_t writes = uint32_t(resource_usage::render_target) | uint32_t(resource_usage::unordered_access) | uint32_t(resource_usage::copy_dest) |
                                uint32_t(resource_usage::resolve_dest);
    if (res == s.read_res) s.read_res = s.read_pipeline = 0;  // used for something else before the back buffer was drawn
    if (res == s.picture || res == s.layer) {
        const bool stays = !(after & kSpecialUsage) && !(after & writes);
        if (stays) {
            if (res == s.picture) s.picture_state = after;
        } else {
            (res == s.picture ? s.picture : s.layer) = 0;
        }
    }
    if ((before & kSpecialUsage) || (after & kSpecialUsage) || !(before & uint32_t(resource_usage::render_target)) || (after & writes) ||
        !(after & uint32_t(resource_usage::shader_resource))) return;
    const resource_desc d = cmd->get_device()->get_resource_desc(resource{res});
    if (!screen_sized(d) || d.texture.samples != 1 || d.texture.levels != 1 || d.texture.depth_or_layers != 1) return;
    const uint64_t merged = res == s.merge_res ? s.merge_pipeline : 0;
    if (res == s.merge_res) s.merge_res = 0;
    if (format_to_typeless(d.texture.format) != format_to_typeless(format(g_bb_format.load())) &&
        (res == s.fmerge_res || (res == s.group_res && s.group_n))) {
        s.fread_res = res;
        s.fread_state = after;
        s.fread_pipeline = res == s.fmerge_res ? s.fmerge_pipeline : 0;
        s.fmerge_res = 0;
    }
    if (is_layer(res, frame)) {
        s.layer = res;
        s.read_pipeline = s.merge_pipeline = 0;  // the layer is merged after what was blended onto the picture: that was not the HUD
    } else if (format_to_typeless(d.texture.format) == format_to_typeless(format(g_bb_format.load()))) {
        s.picture = res;
        s.picture_state = after;
        s.read_res = res;
        s.read_pipeline = merged;
    }
}

// After all barriers of one call, as the picture's and the layer's often come together.
void capture_layered(command_list* cmd, ListState& s, uint64_t frame) {
    if (!s.layer || !s.picture || s.in_pass || merge_rules(frame) || !g_warp.wants_capture(HudSource::pattern_layer)) return;
    auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    auto* res = reinterpret_cast<ID3D12Resource*>(s.picture);
    if (!list || !g_warp.capture_hud_free(list, res, s.picture_state, HudSource::pattern_layer, frame, s.layer)) return;
    ++g_captures_layer;
    if (tracing(frame)) {
        char name[128];
        describe(name, sizeof(name), cmd->get_device(), s.picture);
        trace_line(frame, "HUD-less copy of %s (the HUD is on a layer of its own, %llx)", name, static_cast<unsigned long long>(s.layer));
    }
    s.layer = s.picture = 0;
}

// A back-buffer-sized texture received a full-screen picture: remember it (replacing the stalest).
int add_composite(uint64_t res) {
    int slot = -1;
    uint64_t oldest = kNever;
    for (int i = kCompositeBase; i < kTargets; ++i) {
        if (!g_targets[i].res.load()) {
            slot = i;
            break;
        }
        const uint64_t f = g_targets[i].scene_frame.load();
        const uint64_t age = f == kNever ? 0 : f;
        if (slot < 0 || age < oldest) {
            oldest = age;
            slot = i;
        }
    }
    if (slot >= 0) reset_target(g_targets[slot], res);
    return slot;
}

// The game made a screen-sized texture ready to show, and it is none of the swap chain's: Streamline's stand-in for a back buffer.
int add_stand_in(uint64_t res, uint64_t frame) {
    const int known = find_target(res);
    if (known >= kFinalBase) reset_target(g_targets[known], 0);
    int slot = -1;
    for (int i = kRealBuffers; i < kBackBuffers; ++i) {
        if (!g_targets[i].res.load()) {
            slot = i;
            break;
        }
        if (slot < 0 || g_targets[i].seen_frame.load() < g_targets[slot].seen_frame.load()) slot = i;
    }
    reset_target(g_targets[slot], res);
    g_targets[slot].seen_frame = frame;
    return slot;
}

// ----------------------------------------------------------------------------------------------------
// Events
// ----------------------------------------------------------------------------------------------------

// The pixel shader's code as a number, 8 bytes at a time.
uint64_t shader_hash(uint32_t count, const pipeline_subobject* subobjects) {
    for (uint32_t i = 0; i < count; ++i) {
        if (subobjects[i].type != pipeline_subobject_type::pixel_shader || !subobjects[i].data) continue;
        const auto& code = *static_cast<const shader_desc*>(subobjects[i].data);
        if (!code.code || !code.code_size) return 0;
        uint64_t h = 0xCBF29CE484222325ull ^ code.code_size;
        const auto* bytes = static_cast<const uint8_t*>(code.code);
        size_t at = 0;
        for (; at + 8 <= code.code_size; at += 8) {
            uint64_t v;
            std::memcpy(&v, bytes + at, 8);
            h = (h ^ v) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; at < code.code_size; ++at) h = (h ^ bytes[at]) * 0x100000001B3ull;
        return h ? h : 1;
    }
    return 0;
}

void on_init_pipeline(device* dev, pipeline_layout, uint32_t count, const pipeline_subobject* subobjects, pipeline pipe) {
    if (!dev || dev->get_api() != device_api::d3d12 || !pipe.handle) return;
    const uint8_t info = describe_pipeline(count, subobjects);
    if (!info) return;
    const uint64_t shader = shader_hash(count, subobjects);
    std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
    g_pipes[pipe.handle] = {info, shader};
}

void on_destroy_pipeline(device*, pipeline pipe) {
    std::unique_lock<std::shared_mutex> lock(g_pipe_mutex);
    g_pipes.erase(pipe.handle);
    for (auto& m : g_merges)
        if (m.load() == pipe.handle) m = 0;
}

void on_bind_pipeline(command_list* cmd, pipeline_stage, pipeline pipe) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    s.pipeline = pipe.handle;
    std::shared_lock<std::shared_mutex> lock(g_pipe_mutex);
    const auto it = g_pipes.find(pipe.handle);
    s.info = it != g_pipes.end() ? it->second.info : 0;
    s.shader = it != g_pipes.end() ? it->second.shader : 0;
}

// Render target 0 changed to `res`.
void bind_target(command_list* cmd, ListState& s, uint64_t res) {
    flush_run(s);
    s.run_res = 0;
    s.bound = res;
    s.target = find_target(res);
    s.cand = 0;
    s.other = 0;
    if (!res) return;
    const uint64_t frame = hooks::game_frame();
    const bool trace = tracing(frame);
    const bool patterns = patterns_on();
    if (!trace && (s.target >= 0 || !patterns)) return;
    device* dev = cmd->get_device();
    const resource_desc d = dev->get_resource_desc(resource{res});
    if (s.target < 0 && !screen_sized(d)) return;
    if (trace) {
        s.run_res = res;
        s.run_frame = frame;
        s.run_pipeline = 0;
        describe(s.run_name, sizeof(s.run_name), dev, res);
        s.trace_dispatches = true;  // a list working on screen-sized textures (after the upscaler)
    }
    if (s.target < 0 && patterns && d.texture.samples == 1 && d.texture.levels == 1 && d.texture.depth_or_layers == 1 &&
        format_to_typeless(d.texture.format) == format_to_typeless(format(g_bb_format.load())))
        s.cand = res;
    else if (s.target < 0 && patterns && d.texture.samples == 1 && d.texture.levels == 1 && d.texture.depth_or_layers == 1)
        s.other = res;
}

void on_bind_render_targets(command_list* cmd, uint32_t count, const resource_view* rtvs, resource_view dsv) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    s.dsv = dsv.handle != 0;
    const uint64_t res = count && rtvs && rtvs[0].handle ? cmd->get_device()->get_resource_from_view(rtvs[0]).handle : 0;
    bind_target(cmd, s, res);
}

void on_begin_render_pass(command_list* cmd, uint32_t count, const render_pass_render_target_desc* rts, const render_pass_depth_stencil_desc* ds) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    s.in_pass = true;
    s.dsv = ds && ds->view.handle;
    const uint64_t res = count && rts && rts[0].view.handle ? cmd->get_device()->get_resource_from_view(rts[0].view).handle : 0;
    bind_target(cmd, s, res);
    if (res && rts[0].load_op == render_pass_load_op::clear && patterns_on()) note_clear(cmd->get_device(), res, rts[0].clear_color, hooks::game_frame());
    // A pass without depth that keeps a finished picture may draw the HUD, and nothing can be copied once it has begun. (The event comes before the pass.)
    if (s.target < 0 || s.target >= kCompositeBase || s.dsv || rts[0].load_op != render_pass_load_op::load || !patterns_on()) return;
    Target& t = g_targets[s.target];
    const uint64_t frame = hooks::game_frame();
    if (t.scene_frame.load() != frame || t.captured_frame.load() == frame) return;
    if (capture(cmd, s.target, D3D12_RESOURCE_STATE_RENDER_TARGET, frame, false)) t.before_pass = true;
}

void on_end_render_pass(command_list* cmd) {
    if (watching()) list_state(cmd).in_pass = false;
}

// The game sends a list to its queue: the pairs of copies on it now belong to the frame it shows next.
void on_execute_command_list(command_queue*, command_list* cmd) {
    if (!cmd || !watching() || !patterns_on()) return;
    g_warp.list_sent(reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native()));
}

void on_reset_command_list(command_list* cmd) {
    if (t_list.cmd == cmd) {
        flush_run(t_list);
        t_list = ListState{};
        t_list.cmd = cmd;
    }
}

void on_draw_any(command_list* cmd, bool full_screen) {
    if (!watching()) return;
    ListState& s = list_state(cmd);
    const bool known = (s.info & kKnown) != 0;
    const bool depth_tested = s.dsv && (s.info & kDepthTest);
    const uint8_t blend = s.info & kBlendMask;
    if (s.run_res) {
        if (!s.run_draws) s.run_pipeline = s.pipeline;
        ++s.run_draws;
        if (!known)
            ++s.run_unknown;
        else if (depth_tested)
            ++s.run_depth;
        else if (blend == kBlendAlpha) {
            ++s.run_alpha;
            if (full_screen) ++s.run_full_alpha;
        }
        else if (blend == kBlendOff && full_screen)
            ++s.run_full;
    }
    if (s.other) {
        // Anything drawn on the picture after its last alpha-blended run means that run was not the HUD (the pair would differ by the effect).
        if (s.fread_res == s.other) s.fread_res = s.fread_pipeline = 0;
        if (!(known && !depth_tested && blend == kBlendAlpha) && s.fmerge_res == s.other) s.fmerge_res = 0;  // the next alpha draw starts a new run
        // Depth-tested draws are 3D geometry: no HUD starts with one, and the scene's many would push the rest out of the list.
        if (g_settings.hud_finder && patterns_on() && s.other == g_foreign_tex.load(std::memory_order_relaxed)) {
            if (depth_tested) s.group_last = 0;
            else note_group(cmd, s, known && blend == kBlendOff && full_screen, hooks::game_frame());
        }
    }
    if (!known || depth_tested || !patterns_on()) return;  // depth-tested draws are 3D geometry, not HUD
    const uint64_t frame = hooks::game_frame();
    if (s.other && blend == kBlendAlpha) watch_foreign(cmd, s, s.other, frame);
    if (const uint64_t picture = s.target >= kFinalBase ? s.bound : s.target < 0 ? s.cand : 0; picture) {
        if (blend == kBlendAlpha)
            watch_merge(cmd, s, picture, frame);
        else if (blend == kBlendOff && full_screen && s.merge_res == picture)
            s.merge_res = 0;  // redrawn
    }

    if (s.target < 0) {
        // A texture of the back buffer's size and format receives a full-screen picture.
        if (s.cand && full_screen && blend == kBlendOff) {
            s.target = add_composite(s.cand);
            s.cand = 0;
            if (s.target >= 0) {
                g_targets[s.target].scene_frame = frame;
                g_targets[s.target].scene_pipeline = s.pipeline;
                g_targets[s.target].drawn_full_screen = true;
            }
        }
        return;
    }
    Target& t = g_targets[s.target];
    const bool back_buffer = s.target < kFinalBase;
    const bool composite = s.target >= kCompositeBase;

    if (blend == kBlendOff) {
        if (!full_screen) return;
        if (back_buffer) {
            learn_merge(s, frame);
            learn_foreign(cmd, s, frame);
        }
        // The full picture is (re)drawn. If it was already copied in this frame by the same pass,
        // that copy came too early (what looked like HUD was part of the picture).
        if (t.captured_frame.load() == frame && (t.before_pass.load() || t.scene_pipeline.load() == s.pipeline)) {
            g_warp.invalidate_capture(back_buffer ? HudSource::pattern_backbuffer : HudSource::pattern_final, frame);
            t.captured_frame = kNever;
            ++g_invalidated;
        }
        t.scene_frame = frame;
        t.scene_pipeline = s.pipeline;
        t.drawn_full_screen = true;
        s.alpha_count = 0;
        return;
    }
    if (!composite && blend == kBlendAlpha) {
        if (s.alpha_target != s.target || s.alpha_frame != frame) {
            s.alpha_target = s.target;
            s.alpha_frame = frame;
            s.alpha_count = 0;
        }
        ++s.alpha_count;
    }
    // Composites are only copied before compute shaders change them (they may never reach the screen).
    if (composite || s.in_pass || blend != kBlendAlpha || t.captured_frame.load() == frame) return;
    // The back buffer holds this frame's picture only once it was drawn or copied there. A game texture
    // that is never drawn full screen is written by compute shaders, which are not tracked.
    const bool picture_ready = t.scene_frame.load() == frame || (!back_buffer && !t.drawn_full_screen.load());
    if (!picture_ready) return;
    if (!back_buffer && t.seen_frame.load() + 240 < frame) return;  // no longer copied to the screen
    // The HUD pieces drawn before that effect: the picture before the first one and right before the effect.
    if (back_buffer) {
        const int skip = g_warp.copy_skip(HudSource::pattern_backbuffer), draw = int(s.alpha_count);
        if (skip >= 2 && (draw == 1 || draw == skip) && !merge_rules(frame) && g_warp.wants_capture(HudSource::pattern_backbuffer)) {
            auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
            auto* res = reinterpret_cast<ID3D12Resource*>(t.res.load());
            if (list && res) g_warp.capture_pieces(list, res, D3D12_RESOURCE_STATE_RENDER_TARGET, frame, draw == skip);
        }
    }
    // Let the first alpha-blended draws through when the copy before them never matched (a screen effect over the whole picture).
    if (int(s.alpha_count) - 1 < g_warp.copy_skip(back_buffer ? HudSource::pattern_backbuffer : HudSource::pattern_final)) return;
    capture(cmd, s.target, D3D12_RESOURCE_STATE_RENDER_TARGET, frame, false);
}

bool on_draw(command_list* cmd, uint32_t vertices, uint32_t instances, uint32_t, uint32_t) {
    on_draw_any(cmd, (vertices == 3 || vertices == 4) && instances == 1);
    return false;
}

bool on_draw_indexed(command_list* cmd, uint32_t indices, uint32_t instances, uint32_t, int32_t, uint32_t) {
    on_draw_any(cmd, (indices == 3 || indices == 6) && instances == 1);
    return false;
}

// Draws the GPU gets its numbers for from a buffer: only the finder looks at them (their size is not known here).
bool on_draw_indirect(command_list* cmd, indirect_command type, resource, uint64_t, uint32_t, uint32_t) {
    if ((type != indirect_command::draw && type != indirect_command::draw_indexed && type != indirect_command::unknown) || !watching() || !g_settings.hud_finder) return false;
    ListState& s = list_state(cmd);
    if (!(s.info & kKnown)) return false;  // Direct3D 12 does not say what kind it is: with compute shaders bound it draws nothing
    if (!s.other || !patterns_on() || s.other != g_foreign_tex.load(std::memory_order_relaxed)) return false;
    if (s.fread_res == s.other) s.fread_res = s.fread_pipeline = 0;
    if (s.dsv && (s.info & kDepthTest)) s.group_last = 0;
    else note_group(cmd, s, false, hooks::game_frame());
    return false;
}

bool on_dispatch(command_list* cmd, uint32_t x, uint32_t y, uint32_t z) {
    if (!watching()) return false;
    const uint64_t frame = hooks::game_frame();
    if (!tracing(frame)) return false;
    ListState& s = list_state(cmd);
    flush_run(s);
    if (s.trace_dispatches)
        trace_line(frame, "dispatch %ux%ux%u groups, pipeline %llx", x, y, z, static_cast<unsigned long long>(s.pipeline));
    return false;
}

void on_barrier(command_list* cmd, uint32_t count, const resource* resources, const resource_usage* old_states, const resource_usage* new_states) {
    if (!watching() || !resources || !old_states || !new_states) return;
    const uint64_t frame = hooks::game_frame();
    const bool trace = tracing(frame);
    const bool patterns = patterns_on();
    if (!trace && !patterns) return;
    ListState& s = list_state(cmd);
    if (trace) flush_run(s);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t res = resources[i].handle;
        if (!res) continue;
        const uint32_t before = uint32_t(old_states[i]), after = uint32_t(new_states[i]);
        if (trace && traced_resource(cmd->get_device(), res)) {
            char name[128];
            describe(name, sizeof(name), cmd->get_device(), res);
            trace_line(frame, "barrier %s: 0x%X -> 0x%X", name, before, after);
            s.trace_dispatches = true;
        }
        if (!patterns) continue;
        watch_layer(cmd, s, res, before, after, frame);
        const bool special_before = (before & kSpecialUsage) != 0, special_after = (after & kSpecialUsage) != 0;
        const bool rt_before = !special_before && (before & uint32_t(resource_usage::render_target));
        int ti = find_target(res);
        if (rt_before && (after == uint32_t(resource_usage::general) || after == uint32_t(resource_usage::present))) {
            if (ti >= kRealBuffers && ti < kBackBuffers) {
                g_targets[ti].seen_frame = frame;
            } else if (ti < 0 || ti >= kFinalBase) {
                const resource_desc d = cmd->get_device()->get_resource_desc(resources[i]);
                if (screen_sized(d) && d.texture.samples == 1 && format_to_typeless(d.texture.format) == format_to_typeless(format(g_bb_format.load())))
                    ti = add_stand_in(res, frame);
            }
        }
        if (ti < 0) continue;
        Target& t = g_targets[ti];
        const bool srv_before = !special_before && (before & uint32_t(resource_usage::shader_resource));
        const bool uav_before = !special_before && (before & uint32_t(resource_usage::unordered_access));
        const bool uav_after = !special_after && (after & uint32_t(resource_usage::unordered_access));
        const bool rt_after = !special_after && (after & uint32_t(resource_usage::render_target));
        if ((rt_before || srv_before) && uav_after && !uav_before) {
            // A compute pass may be about to blend the HUD onto the finished picture.
            // The event comes after the barrier, so the texture is already an unordered-access resource.
            if (t.scene_frame.load() == frame && t.captured_frame.load() != frame)
                capture(cmd, ti, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, frame, true);
        } else if (uav_before && !uav_after && rt_after) {
            // Compute shaders wrote the picture; draws follow.
            if (t.captured_frame.load() != frame) {
                t.scene_frame = frame;
                t.scene_pipeline = 0;
            }
        } else if (rt_before && !rt_after && !uav_after && ti >= kFinalBase) {
            // Drawing into a game texture that reaches the screen is finished (it is read next): this frame's picture.
            if (t.captured_frame.load() != frame) {
                t.scene_frame = frame;
                t.scene_pipeline = 0;
            }
        }
    }
    if (patterns) capture_layered(cmd, s, frame);
}

bool on_clear_render_target_view(command_list* cmd, resource_view rtv, const float color[4], uint32_t, const rect*) {
    if (!watching()) return false;
    const uint64_t frame = hooks::game_frame();
    const bool trace = tracing(frame);
    const bool transparent = color && color[0] == 0.0f && color[1] == 0.0f && color[2] == 0.0f && color[3] == 0.0f;
    if (!trace && !(transparent && patterns_on())) return false;
    device* dev = cmd->get_device();
    const uint64_t res = dev->get_resource_from_view(rtv).handle;
    if (patterns_on()) note_clear(dev, res, color, frame);
    if (!trace) return false;
    if (!traced_resource(dev, res)) return false;
    ListState& s = list_state(cmd);
    flush_run(s);
    char name[128];
    describe(name, sizeof(name), dev, res);
    trace_line(frame, "clear %s to (%.3f, %.3f, %.3f, %.3f)", name, color ? color[0] : 0.0f, color ? color[1] : 0.0f, color ? color[2] : 0.0f,
               color ? color[3] : 0.0f);
    return false;
}

void add_final(uint64_t res, uint64_t frame) {
    int slot = -1;
    uint64_t oldest = kNever;
    for (int i = kFinalBase; i < kCompositeBase; ++i) {
        const uint64_t r = g_targets[i].res.load();
        if (!r) {
            slot = i;
            break;
        }
        if (g_targets[i].seen_frame.load() < oldest) {
            oldest = g_targets[i].seen_frame.load();
            slot = i;
        }
    }
    if (slot < 0) return;
    reset_target(g_targets[slot], res);
    g_targets[slot].seen_frame = frame;
}

// A copy into a back buffer: its source is the game's finished picture.
void on_copy_to(command_list* cmd, uint64_t src, uint64_t dst) {
    const uint64_t frame = hooks::game_frame();
    if (tracing(frame) && (traced_resource(cmd->get_device(), src) || traced_resource(cmd->get_device(), dst))) {
        ListState& s = list_state(cmd);
        flush_run(s);
        char a[128], b[128];
        describe(a, sizeof(a), cmd->get_device(), src);
        describe(b, sizeof(b), cmd->get_device(), dst);
        trace_line(frame, "copy %s -> %s", a, b);
    }
    const int ti = find_target(dst);
    if (ti < 0) return;
    Target& t = g_targets[ti];
    t.scene_frame = frame;
    t.scene_pipeline = 0;
    if (ti >= kFinalBase || !src) return;
    const int si = find_target(src);
    if (si >= kFinalBase && si < kCompositeBase) {
        g_targets[si].seen_frame = frame;
        return;
    }
    if (si >= 0 && si < kFinalBase) return;
    if (si >= kCompositeBase) reset_target(g_targets[si], 0);  // it is a final texture
    const resource_desc d = cmd->get_device()->get_resource_desc(resource{src});
    if (screen_sized(d) && d.texture.samples == 1) add_final(src, frame);
}

bool on_copy_resource(command_list* cmd, resource src, resource dst) {
    if (watching()) on_copy_to(cmd, src.handle, dst.handle);
    return false;
}

bool on_copy_texture_region(command_list* cmd, resource src, uint32_t src_sub, const subresource_box* src_box, resource dst, uint32_t dst_sub,
                            const subresource_box*, filter_mode) {
    if (!watching() || dst_sub != 0) return false;
    if (src_sub != 0 || (src_box && (src_box->left || src_box->top || uint32_t(src_box->right) != g_bb_w.load() ||
                                    uint32_t(src_box->bottom) != g_bb_h.load()))) return false;
    on_copy_to(cmd, src.handle, dst.handle);
    return false;
}

void on_destroy_resource(device*, resource res) {
    if (!res.handle) return;
    for (int i = kRealBuffers; i < kTargets; ++i)
        if (g_targets[i].res.load() == res.handle) reset_target(g_targets[i], 0);
    for (Layer& l : g_layers)
        if (l.res.load() == res.handle) {
            l.frame = kNever;
            l.res = 0;
        }
}

void on_init_swapchain(swapchain* sc) {
    device* dev = sc ? sc->get_device() : nullptr;
    if (!dev || dev->get_api() != device_api::d3d12) return;
    const uint32_t n = std::min<uint32_t>(sc->get_back_buffer_count(), kRealBuffers);
    for (int i = 0; i < kTargets; ++i) reset_target(g_targets[i], 0);
    for (uint32_t i = 0; i < n; ++i) g_targets[i].res = sc->get_back_buffer(i).handle;
    if (n) {
        const resource_desc d = dev->get_resource_desc(sc->get_back_buffer(0));
        g_bb_w = d.texture.width;
        g_bb_h = d.texture.height;
        g_bb_format = uint32_t(d.texture.format);
    }
    g_active = n > 0;
}

void on_destroy_swapchain(swapchain* sc) {
    if (!sc || sc->get_device()->get_api() != device_api::d3d12) return;
    g_active = false;
    for (int i = 0; i < kTargets; ++i) reset_target(g_targets[i], 0);
}

}  // namespace

HudStart g_start;
std::mutex g_start_mutex;

namespace {
// Every 10 seconds where the picture is copied before the HUD.
void start_upkeep() {
    if (!g_settings.hud_finder) return;
    static int64_t log_at = 0;
    if (!log_at) log_at = qpc_now();
    if (ms_since(log_at) < 10000.0) return;
    log_at = qpc_now();
    const uint32_t passes = g_passes.exchange(0), grouped = g_passes_grouped.exchange(0), starts = g_start_copies.exchange(0), stepped = g_stepped_over.exchange(0),
                   over = g_drawn_over.exchange(0);
    if (!passes) return;
    std::lock_guard<std::mutex> lock(g_start_mutex);
    const HudStart::Place* places[HudStart::kPlaces];
    const int n = g_start.Lately(places, HudStart::kPlaces);
    logf(Log::info, "HUD start, last 10 s: the last pass read the picture %u times, %u with draws of its own list before it (%u groups the last time, %d kinds lately); %u copies "
         "before the first group, %u made anew after an effect over the whole screen, %u drawn over", passes, grouped, g_last_groups.load(), n, starts, stepped, over);
    for (int i = 0; i < n; ++i) {
        const auto& p = *places[i];
        if (p.share > 0.0f || p.RuledOut())
            logf(Log::info, "HUD start:   %016llx, %.0f from the end, seen %d times: %.1f%% of the screen drawn over after it%s", static_cast<unsigned long long>(p.key), p.from_end, p.seen,
                 p.share * 100.0f, p.RuledOut() ? ", ruled out for now" : "");
    }
}
}  // namespace

void AtPresent(bool hud_missing) {
    const uint64_t frame = hooks::game_frame();
    static uint64_t last_frame = 0;
    if (frame == last_frame) return;  // a generated picture
    last_frame = frame;
    start_upkeep();
    const uint64_t from = g_trace_from.load();
    if (from == kNever) {
        static int missing = 0;
        static bool traced = false;
        missing = hud_missing ? missing + 1 : std::max(0, missing - 4);
        if (traced || missing < 240) return;
        traced = true;
        g_trace_lines = 0;
        g_trace_to = frame + 2 + kTraceFrames;
        g_trace_from = frame + 2;
        logf(Log::info, "HUD: no picture without the HUD found. What frames %llu to %llu do with screen-sized textures (back buffer %ux%u, format %u; copies so far: back buffer "
                        "%llu, final texture %llu, before compute %llu, HUD on its own layer %llu, before it is merged %llu, dropped %llu):",
             static_cast<unsigned long long>(frame + 2), static_cast<unsigned long long>(frame + 1 + kTraceFrames), g_bb_w.load(), g_bb_h.load(), g_bb_format.load(),
             static_cast<unsigned long long>(g_captures_bb.load()), static_cast<unsigned long long>(g_captures_final.load()),
             static_cast<unsigned long long>(g_captures_compute.load()), static_cast<unsigned long long>(g_captures_layer.load()), static_cast<unsigned long long>(g_captures_merge.load()), static_cast<unsigned long long>(g_invalidated.load()));
        return;
    }
    if (frame >= g_trace_to.load() || frame + 1000 < from) {
        g_trace_from = kNever;
        const uint64_t lines = g_trace_lines.load();
        logf(Log::info, "HUD: end of the two frames, %llu lines%s", static_cast<unsigned long long>(lines), lines > kTraceBudget ? " (cut short)" : "");
    }
}

void RegisterEvents() {
    reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
    reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(on_bind_render_targets);
    reshade::register_event<reshade::addon_event::begin_render_pass>(on_begin_render_pass);
    reshade::register_event<reshade::addon_event::end_render_pass>(on_end_render_pass);
    reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
    reshade::register_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
    reshade::register_event<reshade::addon_event::draw>(on_draw);
    reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
    reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
    reshade::register_event<reshade::addon_event::barrier>(on_barrier);
    reshade::register_event<reshade::addon_event::clear_render_target_view>(on_clear_render_target_view);
    reshade::register_event<reshade::addon_event::copy_resource>(on_copy_resource);
    reshade::register_event<reshade::addon_event::copy_texture_region>(on_copy_texture_region);
    reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
}

}  // namespace hsf::reflex2::hud
