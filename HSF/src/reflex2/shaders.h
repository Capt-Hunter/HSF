#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.
// HLSL for the add-on's own small passes, compiled at start-up with d3dcompiler_47.dll (shader model 5.1,
// root signatures declared in the shaders).

namespace hsf::reflex2::shaders {

#define R2W_CS_RS                                                                                          \
    "#define RS \"RootConstants(num32BitConstants=32, b0), DescriptorTable(SRV(t0, numDescriptors=4)), " \
    "DescriptorTable(UAV(u0, numDescriptors=4)), StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP)\"\n"

// The game's depth (any depth format DLSS accepts) -> R32_FLOAT, recorded right after DLSS. Copies the
// DLSS depth subrect (base, size) to the top-left corner of the copy.
constexpr const char* kDepthCopy = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; };
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = src.Load(int3(id.xy + base, 0));
}
)hlsl";

// The game's depth (Streamline tag or DLSS copy, any resolution) -> the warp's depth texture: the depth
// the warp's own projection (near_o, far_o, standard Z) gives each pixel's view distance. The game's
// depth value d is at distance w = |lin_b / (d - lin_a)|. Nearest sample of the source area
// (base, extent) for every output pixel.
constexpr const char* kDepthConvert = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; uint2 extent; float lin_a; float lin_b; float near_o; float far_o; uint probe; uint unused; };
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
RWByteAddressBuffer stats : register(u1);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(size);
    const int2 p = int2(base) + min(int2(uv * float2(extent)), int2(extent) - 1);
    const float d = src.Load(int3(p, 0));
    float w = abs(lin_b / (d - lin_a));
    w = (w < far_o) ? max(w, near_o) : far_o;  // the far plane, infinity and NaN: far
    dst[id.xy] = far_o / (far_o - near_o) * (1.0 - near_o / w);
    // Concentrate samples around the centre where a narrow subject can pass between columns.
    // The first word belongs to HUD coverage.
    [branch] if (probe && id.x < 13 && id.y < 9) {
        const float xs[13] = {0.085, 0.18, 0.34, 0.41, 0.455, 0.478, 0.50, 0.522, 0.545, 0.59, 0.66, 0.82, 0.915};
        float2 at = float2(xs[id.x], 0.44 + 0.04 * id.y);
        int2 k = int2(base) + min(int2(at * extent), int2(extent) - 1);
        float z = abs(lin_b / (src.Load(int3(k, 0)) - lin_a));
        stats.Store(4 * (1 + id.y * 13 + id.x), asuint(z > near_o && z < far_o ? z : far_o));
    }
}
)hlsl";

// Fills a texture with one value (the warp's depth when the game's cannot be used: the far plane).
constexpr const char* kFill = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float value; uint unused; };
RWTexture2D<float> dst : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = value;
}
)hlsl";

// HUD coverage: where the finished frame differs from the HUD-less picture (dilated by `radius` pixels),
// written as a premultiplied UI layer: rgb = frame * a, a = 0 or 1. Counts the covered pixels.
// The HUD drawn onto a picture in the game's own colours, before its last pass to the screen changes them (2026-12-20, RE Village: an
// R11G11B10 picture, the HUD blended onto it, then one full-screen pass to the back buffer). HSF copies that picture right before the HUD
// draws (t0) and right before the last pass (t1): where the two are equal there is no HUD. The finished frame (t2) gives the scene's shown
// colour there; behind the HUD, the shown colour of the scene is looked up from what the last pass made of the same colour elsewhere
// (one table per channel, 256 steps of x / (1 + x)). u0 the HUD-less picture in the frame's colours, u1 the tables (sum, count).
constexpr const char* kForeign = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; };
Texture2D<float4> before : register(t0);
Texture2D<float4> after : register(t1);
Texture2D<float4> shown : register(t2);
RWTexture2D<float4> dst : register(u0);
RWByteAddressBuffer bins : register(u1);
static const uint kBins = 256;
static const float kScale = 256.0;
uint bin_of(float x) { x = max(x, 0.0); return min(kBins - 1, uint(x / (1.0 + x) * kBins)); }
bool hud_at(int3 p) { const float3 d = abs(before.Load(p).rgb - after.Load(p).rgb); return max(d.r, max(d.g, d.b)) > 0.0; }

[RootSignature(RS)]
[numthreads(256, 1, 1)]
void clear_main(uint3 id : SV_DispatchThreadID)
{
    if (id.x < 3 * kBins * 2) bins.Store(id.x * 4, 0);
}

groupshared uint g_sum[3 * kBins];
groupshared uint g_count[3 * kBins];
// Every second pixel each way is enough for the tables.
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void gather_main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    for (uint k = gi; k < 3 * kBins; k += 256) { g_sum[k] = 0; g_count[k] = 0; }
    GroupMemoryBarrierWithGroupSync();
    const uint2 xy = id.xy * 2;
    if (xy.x < size.x && xy.y < size.y) {
        const int3 p = int3(xy, 0);
        if (!hud_at(p)) {
            const float3 c = before.Load(p).rgb;
            const float3 o = saturate(shown.Load(p).rgb);
            [unroll] for (uint ch = 0; ch < 3; ++ch) {
                const uint b = ch * kBins + bin_of(c[ch]);
                InterlockedAdd(g_sum[b], uint(o[ch] * kScale + 0.5));
                InterlockedAdd(g_count[b], 1);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = gi; j < 3 * kBins; j += 256)
        if (g_count[j]) {
            uint unused;
            bins.InterlockedAdd(j * 8, g_sum[j], unused);
            bins.InterlockedAdd(j * 8 + 4, g_count[j], unused);
        }
}

// The shown colour for step b of a channel, from the nearest filled step (-1: none within 32).
float lookup(uint ch, int b)
{
    [loop] for (int r = 0; r <= 32; ++r) {
        [unroll] for (int s = -1; s <= 1; s += 2) {
            const int at = b + r * s;
            if (at < 0 || at >= int(kBins)) continue;
            const uint2 v = bins.Load2((ch * kBins + uint(at)) * 8);
            if (v.y) return float(v.x) / (float(v.y) * kScale);
        }
    }
    return -1.0;
}

[RootSignature(RS)]
[numthreads(16, 16, 1)]
void build_main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const int3 p = int3(id.xy, 0);
    const float4 o = shown.Load(p);
    if (!hud_at(p)) { dst[id.xy] = o; return; }
    const float3 c = before.Load(p).rgb;
    float3 r = o.rgb;
    [unroll] for (uint ch = 0; ch < 3; ++ch) {
        const float x = max(c[ch], 0.0), f = x / (1.0 + x) * kBins - 0.5;
        const int b0 = clamp(int(floor(f)), 0, int(kBins) - 1), b1 = min(b0 + 1, int(kBins) - 1);
        const float v0 = lookup(ch, b0), v1 = lookup(ch, b1);
        if (v0 >= 0 && v1 >= 0) r[ch] = lerp(v0, v1, saturate(f - b0));
        else if (v0 >= 0) r[ch] = v0;
        else if (v1 >= 0) r[ch] = v1;
    }
    dst[id.xy] = float4(r, o.a);
}
)hlsl";

constexpr const char* kCoverage = R2W_CS_RS R"hlsl(
// mode 0: regular UI layer, 1: FG difference mask, 2: UI colour/alpha, 3: UI alpha, 4: FG difference as a see-through layer (SDR only).
// strict (FG difference modes): only a difference that stands out is HUD (stands_out); 0 when `frame` is the copy right after the HUD draw.
cbuffer Params : register(b0) { uint2 size; float threshold; uint radius; uint mode; uint strict; uint2 unused; };
Texture2D<float4> frame : register(t0);
Texture2D<float4> hudless : register(t1);
Texture2D<float4> tagged_ui : register(t2);
RWTexture2D<float4> ui : register(u0);
RWByteAddressBuffer stats : register(u1);
RWTexture2D<float4> coverage : register(u2);  // FG: rgb = the HUD's own colour times its opacity (mode 4 only), a = opacity
groupshared uint g_count, g_wide;
static const uint kWideOffset = 472;  // byte offset of the "wide" counter, after the depth probes (warp.cpp kWideOffset)
// See-through HUD (from reflex2warp v0.7.2 by JeanueOW, MIT). The real frame and its HUD-less picture show the same scene, so the HUD's
// opacity can be measured: the smallest one that keeps its colour inside 0..1. Dark shadows and white letters are fitted with one common
// opacity, so a nearly black channel is never divided by. Returns the HUD's colour times its opacity, and the opacity.
float4 paired_ui(float3 c, float3 h)
{
    float3 d = c - h;
    float3 lower = max(-d / max(h, 1e-5), d / max(1 - h, 1e-5));
    float alpha = saturate(max(lower.x, max(lower.y, lower.z)));
    float dark = saturate(-dot(d, h) / max(dot(h, h), 1e-6));
    float light = saturate(dot(d, 1 - h) / max(dot(1 - h, 1 - h), 1e-6));
    if (dark > 0 && all(abs(d + h * dark) < 0.005)) alpha = dark;
    else if (light > 0 && all(abs(d - (1 - h) * light) < 0.005)) alpha = light;
    return float4(clamp(d + h * alpha, 0, alpha), alpha);
}
// A real HUD stands out from the scene around it: its difference is much larger than the difference 10 and 40 pixels
// away. A soft change spread over the picture (a mod that changes the colours after HSF's HUD-less copy, such as DLSS 5
// in RenoDX) is about as large there, so it is not HUD. Such pixels are counted as "wide" (stats offset 4).
float diff_at(int2 p)
{
    const float3 c = frame.Load(int3(p, 0)).rgb;
    const float3 h = hudless.Load(int3(p, 0)).rgb;
    const float3 d = abs(c - h);
    const float scale = max(1.0, max(h.r, max(h.g, h.b)));  // relative above 1 (scRGB HDR)
    return max(d.r, max(d.g, d.b)) / scale;
}
bool stands_out(int2 p, float d, int2 hi)
{
    static const int2 dirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1), int2(1, -1), int2(-1, 1)};
    float lo0 = 1e9, lo1 = 1e9;  // the two smallest differences around
    [unroll] for (int k = 0; k < 16; ++k)
    {
        const int2 q = clamp(p + dirs[k & 7] * (k < 8 ? 10 : 40), int2(0, 0), hi);
        const float e = diff_at(q);
        if (e < lo0) { lo1 = lo0; lo0 = e; }
        else if (e < lo1) lo1 = e;
    }
    return d - lo1 > threshold && lo1 < 0.5 * d;
}
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) { g_count = 0; g_wide = 0; }
    GroupMemoryBarrierWithGroupSync();
    if (id.x < size.x && id.y < size.y)
    {
        const int r = (int)radius;
        const int2 hi = int2(size) - 1;
        float a = 0;
        if (mode == 1 || mode == 4) {
            const float d = diff_at(int2(id.xy));
            // Counted even with strict off: the see-through HUD and the safety net read it (warp.cpp kWideShare).
            if (d > threshold && !stands_out(int2(id.xy), d, hi)) InterlockedAdd(g_wide, 1);
        }
        [loop] for (int y = -r; y <= r && a == 0; ++y)
        {
            [loop] for (int x = -r; x <= r && a == 0; ++x)
            {
                const int2 p = clamp(int2(id.xy) + int2(x, y), int2(0, 0), hi);
                [branch] if (mode >= 2 && mode != 4) {
                    const float4 sample_ui = tagged_ui.Load(int3(p, 0));
                    if ((mode == 3 ? sample_ui.r : sample_ui.a) > 0.01) a = 1;
                } else {
                    const float d = diff_at(p);
                    // With frame generation only a difference that stands out is HUD (see stands_out).
                    if (d > threshold && (mode == 0 || !strict || stands_out(p, d, hi))) a = 1;
                }
            }
        }
        if (mode == 0)
            ui[id.xy] = a > 0 ? float4(frame.Load(int3(id.xy, 0)).rgb * a, a) : 0;
        else if (mode == 4)
            coverage[id.xy] = a > 0 ? paired_ui(saturate(frame.Load(int3(id.xy, 0)).rgb), saturate(hudless.Load(int3(id.xy, 0)).rgb)) : 0;
        else
            coverage[id.xy] = float4(0, 0, 0, a);
        if (a > 0) InterlockedAdd(g_count, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && g_count) stats.InterlockedAdd(0, g_count);
    if (gi == 0 && g_wide) stats.InterlockedAdd(kWideOffset, g_wide);
}
)hlsl";

// First-person weapon mask from the game's depth: red = 1 where nearer than the threshold.
constexpr const char* kMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint2 base; uint2 extent; float threshold; uint inverted; };
Texture2D<float> depth : register(t0);
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(size);
    const int2 p = int2(base) + min(int2(uv * float2(extent)), int2(extent) - 1);
    const float d = depth.Load(int3(p, 0));
    const bool nearer = inverted ? (d > threshold) : (d < threshold);
    mask[id.xy] = nearer ? 1.0 : 0.0;
}
)hlsl";

// First-person cameras: what is nearer than `limit` (game units) stays where it is (the hands, the weapon), from the
// warp's own depth (its projection: near_o, far_o, standard Z). (After chasmlol's reflex2-framewarp-reshade, MIT.)
constexpr const char* kNearMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float near_o; float far_o; float limit; uint3 unused; };
Texture2D<float> depth : register(t0);
RWTexture2D<float> mask : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const float d = depth.Load(int3(id.xy, 0));
    const float k = 1.0 - d * (far_o - near_o) / far_o;
    const float w = k > 1e-6 ? near_o / k : far_o;
    mask[id.xy] = w < limit ? 1.0 : 0.0;
}
)hlsl";

// A character carried along by a third-person camera does not have the motion of stationary scenery.
// Compare current-to-previous UV motion with that predicted by the camera. At rest or without vectors,
// look for a raised foreground silhouette. A floor or a flat wall at the pivot depth is not enough.
constexpr const char* kCharacterMask = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) {
    uint2 size; float near_o; float far_o;
    float pivot; float lin_a; float lin_b; uint radius;
    uint2 mv_size; float2 mv_scale;
    row_major float4x4 to_previous;
    uint depth_pivot;
};
Texture2D<float> depth : register(t0);
Texture2D<float2> motion : register(t1);
RWTexture2D<float> mask : register(u0);
float distance_at(int2 p)
{
    float d = depth.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0));
    return near_o / max(1.0 - d * (1.0 - near_o / far_o), 1e-6);
}
float2 velocity(float2 uv)
{
    return motion.Load(int3(min(uint2(saturate(uv) * mv_size), mv_size - 1), 0)) * mv_scale;
}
bool foreground(int2 p, float z)
{
    float2 uv = (float2(p) + 0.5) / float2(size);

    // Probe both sides at several distances so that a narrow limb and a broad torso both qualify.
    int dx = max(1, int(size.y * 0.08));
    float left = max(distance_at(p - int2(dx, 0)), distance_at(p - int2(3 * dx, 0)));
    float right = max(distance_at(p + int2(dx, 0)), distance_at(p + int2(3 * dx, 0)));
    left = max(left, distance_at(p - int2(6 * dx, 0)));
    right = max(right, distance_at(p + int2(6 * dx, 0)));
    // A wide foreground can span both outer probes. Check the same side
    // columns used to confirm the depth estimate before ruling it out.
    [branch] if (depth_pivot && uv.x > 0.085 && uv.x < 0.915) {
        left = max(left, distance_at(int2(size.x * 0.085, p.y)));
        right = max(right, distance_at(int2(size.x * 0.915, p.y)));
    }
    bool silhouette = min(left, right) > z * 1.09;
    [branch] if (mv_size.x != 0) {
        float4 prev = mul(float4(uv * float2(2,-2) + float2(-1,1), lin_a + lin_b / z, 1), to_previous);
        float2 sample_uv = velocity(uv);
        if (prev.w > 1e-5 && all(abs(sample_uv) <= 1.0)) {
            float2 expected = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5 - uv) * size;
            float2 actual = sample_uv * size;
            float speed = length(expected);
            float residual = length(actual - expected);
            float noise = max(2.5, size.y * 0.0025);
            if (speed > noise && residual < max(noise * 0.6, speed * 0.12)) silhouette = false;
            else if (!silhouette && residual > max(noise, speed * 0.24)) {
                // A zero-filled vector texture must not turn the entire floor into a stationary foreground.
                float2 offset = float2(3 * dx, 0) / size;
                float2 a = velocity(uv - offset), b = velocity(uv + offset);
                bool neighbours = (all(abs(a) <= 1) && length((a - sample_uv) * size) > noise) ||
                                  (all(abs(b) <= 1) && length((b - sample_uv) * size) > noise);
                silhouette = neighbours && (length(actual) < speed * 0.8 || max(left, right) > z * 1.05);
            }
        }
    }
    return silhouette;
}
uint classify(int2 p)
{
    float2 offset = (float2(p) + 0.5 - float2(size) * 0.5) / size.y;
    float z = distance_at(p);
    bool keep = false;
    [branch] if (abs(offset.x) <= 0.67 && offset.y >= -0.42 && z >= pivot * 0.25 && z <= pivot * 1.40 && z < far_o * 0.99)
        keep = foreground(p, z);
    return keep ? 1 : 0;
}
// Cover fine edges lost when upscaling depth. Include adjacent tiles so no seams appear at group boundaries.
groupshared uint tile[20][20];
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    for (uint i = gi; i < 400; i += 256) {
        int2 k = int2(i % 20, i / 20);
        int2 p = clamp(int2(group.xy * 16) + k - 2, int2(0, 0), int2(size) - 1);
        tile[k.y][k.x] = classify(p);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= size)) return;
    uint keep = 0;
    for (uint y = 2 - radius; y <= 2 + radius; ++y)
        for (uint x = 2 - radius; x <= 2 + radius; ++x)
            keep |= tile[tid.y + y][tid.x + x];
    mask[id.xy] = keep ? 1.0 : 0.0;
}
)hlsl";

// Character memory (after MFGAdaUnlock-RenoDx's Frame Warp, MIT): what the character mask found stays held on screen and fades to half in about
// 0.15 s, so parts found in one picture and missed in the next add up during a turn. `keep`: how much of the held value is left since the last mask.
constexpr const char* kCharacterHold = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; float keep; uint unused; };
RWTexture2D<float> mask : register(u0);
RWTexture2D<float> hold : register(u1);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= size)) return;
    const float now = mask[id.xy];
    const float held = max(now, hold[id.xy] * keep);
    hold[id.xy] = held;
    mask[id.xy] = max(now, held >= 0.5 ? 1.0 : 0.0);
}
)hlsl";

// Frame generation: every picture of a group is warped with one depth, that of the group's own game frame, but the pictures before it were drawn further back on the
// camera's way. And what a turn uncovers (beside the character, at posts and at the screen's edge) is in that game frame in most cases, as it is further along the same turn.
// Four stages with the same tables:
// 0: both maps empty. 1: every pixel of the game frame goes to where the shown view (u0) and the drawn picture (u1) have it, the nearest one wins. The character and the HUD stay
// where they are; in u0 they are 0, which nothing replaces. 2: the drawn picture's map becomes the warp's depth, its gaps take the farthest neighbour.
// 3: after the warp, pixels that the drawn picture does not have, or has at a depth edge, come from the game frame. Alpha -1 marks them for the blit.
constexpr const char* kCarry = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; uint stage; float near_far; row_major float4x4 m; };  // m: game frame to drawn picture, in stage 3 back
Texture2D<float> depth : register(t0);      // stage 1: the game frame's. Stage 3: the drawn picture's
Texture2D<float4> colour : register(t1);    // stage 1: the HUD's layer. Stage 3: the game frame without the HUD
Texture2D<float> mask : register(t2);       // the character
ByteAddressBuffer cameras : register(t3);   // Latewarp's matrix buffer: shown to drawn, drawn to shown
RWTexture2D<uint> shown : register(u0);
RWTexture2D<uint> drawn : register(u1);
RWTexture2D<float> result : register(u2);
RWTexture2D<float4> picture : register(u3);
SamplerState nearest : register(s0);
static const uint EMPTY = 0xFFFFFFFFu;
float4x4 camera(uint at) { return float4x4(asfloat(cameras.Load4(at)), asfloat(cameras.Load4(at + 16)), asfloat(cameras.Load4(at + 32)), asfloat(cameras.Load4(at + 48))); }
float4 clip(float2 at, float d) { return float4(at / size * float2(2, -2) + float2(-1, 1), d, 1); }
float3 place(float4 c) { return float3((c.xy / c.w * float2(0.5, -0.5) + 0.5) * size, c.z / c.w); }  // pixels, depth
float away(float d) { return 1.0 / max(1.0 - d * (1.0 - near_far), 1e-6); }                          // distance in near planes
bool lands(float4 c, out float3 p)
{
    p = c.w > 1e-6 ? place(c) : float3(-1, -1, -1);
    return all(p.xy >= 0) && all(p.xy < float2(size)) && p.z > 0 && p.z <= 1;
}
float seen(int2 p) { const uint v = shown[clamp(p, 0, int2(size) - 1)]; return v == EMPTY ? -1 : asfloat(v); }
float between(float a, float b) { return a > 0 && b > 0 ? max(a, b) : -1; }
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const int2 p = int2(id.xy);
    if (any(id.xy >= size)) return;
    [branch] if (stage == 0) {
        shown[p] = EMPTY;
        drawn[p] = EMPTY;
        return;
    }
    [branch] if (stage == 1) {
        const float d = depth.Load(int3(p, 0));
        const bool still = mask.Load(int3(p, 0)) > 0.5;
        uint old;
        if (still || colour.Load(int3(p, 0)).a > 0.001) InterlockedMin(shown[p], 0u, old);
        if (still) {
            InterlockedMin(drawn[p], asuint(d), old);
            return;
        }
        const float4 c = mul(clip(p + 0.5, d), m);
        float3 q;
        if (lands(c, q)) InterlockedMin(drawn[uint2(q.xy)], asuint(q.z), old);
        if (lands(mul(c, camera(64)), q)) InterlockedMin(shown[uint2(q.xy)], asuint(q.z), old);
        return;
    }
    [branch] if (stage == 2) {
        uint v = drawn[p];
        [branch] if (v == EMPTY) {
            static const int2 ways[4] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1)};
            uint far_v = 0;
            [loop] for (int k = 0; k < 4; ++k) {
                [loop] for (int i = 1; i <= 96; ++i) {
                    const int2 q = p + ways[k] * i;
                    if (any(q < 0) || any(q >= int2(size))) break;
                    const uint n = drawn[q];
                    if (n != EMPTY) { far_v = max(far_v, n); break; }
                }
            }
            v = far_v ? far_v : asuint(1.0);
        }
        result[p] = asfloat(v);
        return;
    }
    float d = seen(p);
    if (d < 0) d = between(seen(p - int2(1, 0)), seen(p + int2(1, 0)));
    if (d < 0) d = between(seen(p - int2(0, 1)), seen(p + int2(0, 1)));
    if (d <= 0) return;  // in neither picture, or it stays
    const float4 c = mul(clip(p + 0.5, d), camera(0));
    if (c.w <= 1e-6) return;
    const float3 q = place(c);
    bool missing = any(q.xy < 1.0) || any(q.xy > float2(size) - 1.0);
    [branch] if (!missing) {
        const float z = away(q.z);
        const float near_z = z * 0.94, far_z = z * 1.06;
        [unroll] for (int g = 0; g < 4; ++g) {  // the four pixels around each corner: 16 pixels in four reads
            const int2 o = int2(g & 1, g >> 1) * 2 - 1;
            const float4 n = depth.Gather(nearest, (q.xy + o) / size);
            const float4 w = 1.0 / max(1.0 - n * (1.0 - near_far), 1e-6);
            if (any(w < near_z) || any(w > far_z)) missing = true;
        }
        // The warp also speckles on both sides of a depth edge, as far as the far background moved there.
        const float4 back = mul(clip(p + 0.5, 0.99999), camera(0));
        const float2 moved = (back.w > 1e-6 ? place(back).xy : q.xy) - (p + 0.5);
        [branch] if (!missing && dot(moved, moved) > 0.25) {
            const int steps = clamp(int(length(moved) * 0.75), 2, 12);  // up to twice as far, a read every three pixels or so
            [loop] for (int k = -steps; k <= steps && !missing; ++k) {
                const float n = away(depth.Load(int3(clamp(int2(q.xy + moved * (k * 2.0 / steps)), 0, int2(size) - 1), 0)));
                missing = n < near_z || n > far_z;
            }
        }
    }
    if (!missing) return;
    const float4 e = mul(c, m);
    if (e.w <= 1e-6) return;
    const float2 f = place(e).xy - 0.5;
    if (any(f < -0.5) || any(f > float2(size) - 0.5)) return;
    const int2 i = int2(floor(f)), hi = int2(size) - 1;
    const float2 s = f - i;
    // Only from neighbours that are not the character.
    float4 sum = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 o = int2(k & 1, k >> 1), n = clamp(i + o, 0, hi);
        const float w = (o.x ? s.x : 1 - s.x) * (o.y ? s.y : 1 - s.y) * (mask.Load(int3(n, 0)) > 0.5 ? 0 : 1);
        sum += float4(colour.Load(int3(n, 0)).rgb, 1) * w;
    }
    if (sum.w > 0.01) picture[p] = float4(sum.rgb / sum.w, -1);
}
)hlsl";

// Writes the warped picture into a back buffer (the game's, or the overlay's; any format), optionally
// tinting the HUD coverage (magenta) or the no-warp mask (green). `convert` turns the game's encoding into
// the overlay's when the overlay could not use the game's colour space: 1 = HDR10 (PQ, BT.2020) to scRGB,
// 2 = sRGB to scRGB.
constexpr const char* kBlit = R"hlsl(
#define RS "RootConstants(num32BitConstants=8, b0), CBV(b1, flags = DATA_VOLATILE), DescriptorTable(SRV(t0, numDescriptors=5), visibility=SHADER_VISIBILITY_PIXEL)"
cbuffer Params : register(b0) { uint debug_view; uint convert; float2 size; float strength; uint max_hud_pixels; uint mask_slot; uint mask_flags; };
// Latewarp's matrix buffer of this warp (row vectors): the shown view's clip space -> the drawn picture's, and back.
cbuffer Cameras : register(b1) { row_major float4x4 to_drawn; row_major float4x4 from_drawn; };
Texture2D<float4> warped : register(t0);
Texture2D<float4> ui : register(t1);
Texture2D<float4> mask : register(t2);           // blit: no-warp mask (red); compose: the FG HUD layer (see kCoverage)
Buffer<uint> mask_count : register(t3);
Texture2D<float4> previous_mask : register(t4);
struct V { float4 pos : SV_Position; };
[RootSignature(RS)]
V vs_main(uint id : SV_VertexID)
{
    V o;
    const float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 pq_to_nits(float3 n)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 p = pow(saturate(n), 1.0 / m2);
    return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float3 srgb_to_linear(float3 c)
{
    return c <= 0.04045 ? c / 12.92 : pow((abs(c) + 0.055) / 1.055, 2.4);
}
// Reflect uncovered pixels across the original picture's border, then map them back into the
// warped image. Filtering only the reflected area avoids dragging stale border pixels inward.
float3 edge_smear(int2 p, float3 here)
{
    float3 result = here;
    const float2 at = float2(p) + 0.5;
    const float2 ndc = at / size * float2(2, -2) + float2(-1, 1);
    const float4 from = mul(float4(ndc, 0.99999, 1.0), to_drawn);
    [branch] if (strength > 0.01 && from.w > 1e-6 && any(abs(from.xy) > from.w))
    {
        // A one-pixel inset keeps rounded taps on the valid side of both edges at a corner.
        const float2 limit = (1.0 - 2.0 / size) * from.w;
        // Only reuse a thin strip of scenery: a wide reflection can copy the player into the exposed edge. Keep the blur inside
        // that strip too. (Reflex2Warp v0.7.4, MIT.)
        const float2 border = clamp(from.xy, -limit, limit);
        const float2 reach = max(8.0 / size, 0.035) * from.w;
        const float2 reflected = border + clamp(border - from.xy, -reach, reach);
        const float4 back = mul(float4(reflected, from.zw), from_drawn);
        const float2 centre = clamp((back.xy / max(back.w, 1e-6) * float2(0.5, -0.5) + 0.5) * size, 0.5, size - 0.5);
        const float2 delta = centre - at;
        const float spanLimit = clamp(min(size.x, size.y) * 0.008, 1.0, 32.0);
        const float2 span = delta * min(0.2 * strength, spanLimit / max(length(delta), 1.0));
        float3 sum = 0.0;
        float weight = 0.0;
        [unroll] for (int i = 0; i < 8; ++i)
        {
            const float2 q = centre + span * ((i + 0.5) * 0.25 - 1.0);
            const int3 k = int3(clamp(q, 0.0, size - 1.0), 0);
            const float w = all(q >= 0.0) && all(q < size) && ui.Load(k).a <= 0.001 && mask.Load(k).r < 0.5 ? 1.0 : 0.0;
            sum += warped.Load(k).rgb * w;
            weight += w;
        }
        // A short reflection can land entirely on the HUD. Look a little further inward.
        [branch] if (weight == 0.0)
        {
            const int3 k = int3(clamp(centre + 2.0 * delta / max(length(delta), 1.0), 0.0, size - 1.0), 0);
            weight = ui.Load(k).a <= 0.001 && mask.Load(k).r < 0.5 ? 1.0 : 0.0;
            sum = warped.Load(k).rgb;
        }
        if (back.w > 1e-6 && weight > 0.0 && ui.Load(int3(p, 0)).a <= 0.001 && mask.Load(int3(p, 0)).r < 0.5)
            result = sum / weight;
    }
    return result;
}
// Check the mask on the GPU before applying it, even to the first picture of a group.
// A mismatch must never replace an interpolated scene with a rendered one.
struct Composed { float4 color : SV_Target0; float4 ui : SV_Target1; };
[RootSignature(RS)]
Composed ps_compose(V i)
{
    const int3 p = int3(i.pos.xy, 0);
    const float4 m = warped.Load(p);
    float4 layer = 0;
    bool see_through = false;
    // The see-through HUD needs the frame and its HUD-less picture to match outside the HUD: not where more than 2% of the
    // screen differs softly (kCoverage's wide count, warp.cpp kWideShare). Then the HUD is held solid.
    const uint max_wide = uint(size.x * size.y * 0.02);
    // HUD safety net (flag 16 from the CPU for the last moments, flag 64: this mask's own count): the picture changed softly after the HUD-less
    // copy (DLSS 5 in RenoDX's present mode), so the mask is not the HUD. No cut-out: the HUD moves with the warp, but no halos or flashes.
    // The net needs a soft change over more than 25% of the screen (warp.cpp kNetShare): a HUD's own see-through panels and glows reach
    // 3 to 19% (2026-12-20, BLACKTAIL), DLSS 5 in RenoDX about 48% (AC Shadows).
    const uint max_net = uint(size.x * size.y * 0.25);
    const bool soft = (mask_flags & 16) != 0 || ((mask_flags & 64) != 0 && mask_count[2 + mask_slot] > max_net);
    [branch] if (soft) {
        Composed plain;
        plain.color = float4(m.rgb, 1.0);
        plain.ui = 0;
        return plain;
    }
    [branch] if (mask_count[mask_slot] <= max_hud_pixels) {
        layer = mask.Load(p);
        see_through = (mask_flags & 4) != 0 && mask_count[2 + mask_slot] <= max_wide;
        // HUD hold (flag 32, after MFGAdaUnlock-RenoDx's Frame Warp, MIT): right beside this mask's HUD, the previous game frame's HUD also stays
        // still, so a HUD edge that flickers in and out of the difference mask does not wobble.
        [branch] if ((mask_flags & 32) && layer.a == 0 && mask_count[mask_slot ^ 1] <= max_hud_pixels) {
            const float4 before = previous_mask.Load(p);
            [branch] if (before.a > 0) {
                bool beside = false;
                [unroll] for (int k = 0; k < 8 && !beside; ++k) {
                    static const int2 ring[8] = {int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2), int2(2, 2), int2(-2, -2), int2(2, -2), int2(-2, 2)};
                    beside = mask.Load(int3(clamp(p.xy + ring[k], int2(0, 0), int2(size) - 1), 0)).a > 0;
                }
                if (beside) layer = float4(0, 0, 0, 1);
            }
        }
    } else if ((mask_flags & 1) && mask_count[mask_slot ^ 1] <= max_hud_pixels) {
        layer = previous_mask.Load(p);
        see_through = (mask_flags & 8) != 0 && mask_count[2 + (mask_slot ^ 1)] <= max_wide;
    } else if (mask_flags & 2) {
        // Both candidates failed. Keep this picture stationary for every repeat.
        // Neither the mismatched scene nor the previous frame should be visible.
        Composed original;
        original.color = original.ui = float4(m.rgb, 1.0);
        return original;
    }
    const float3 under = ui.Load(p).rgb;
    Composed o;
    const float a = layer.a;
    [branch] if (see_through && a > 0 && a < 0.98) {
        // See-through HUD (after reflex2warp v0.7.2, MIT): take the HUD's own colour, measured on the real frame, off this picture.
        // What is left is this picture's own scene behind the HUD, so it moves with the warp. Where that cannot be right (nearly
        // opaque letters, where 8-bit rounding is divided up; or a HUD that changed since), the real frame's HUD-less scene fills in.
        float t = 1 - a;
        const float3 recovered = (m.rgb - layer.rgb) / t;
        const float3 excess = max(-recovered, recovered - 1);
        const float miss = max(excess.r, max(excess.g, excess.b));
        const float fill = max(smoothstep(0.80, 0.98, a), smoothstep(0.01, 0.04, miss));
        const float3 background = lerp(saturate(recovered), under, fill);
        t *= 1 - fill;  // a filled share stays with the HUD layer (held still)
        o.color = float4(background, 1.0);
        // The UI layer goes to Frame Warp unpremultiplied: over the scene at zero warp it gives this picture back exactly.
        o.ui = float4((m.rgb - t * background) / max(1 - t, 1e-4), 1 - t);
        return o;
    }
    const float b = see_through ? (a > 0 ? 1.0 : 0.0) : a;
    o.color = float4(b > 0 ? lerp(m.rgb, under, b) : m.rgb, 1.0);
    o.ui = b > 0 ? float4(m.rgb * b, b) : 0;
    return o;
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target
{
    const int3 p = int3(i.pos.xy, 0);
    float4 c = warped.Load(p);
    if (c.a >= 0) c.rgb = edge_smear(p.xy, c.rgb);  // (below 0: kCarry filled it)
    const float peak = max(1.0, max(c.r, max(c.g, c.b)));
    if (debug_view == 1) c.rgb = lerp(c.rgb, float3(1, 0, 1) * peak, 0.6 * ui.Load(p).a);
    else if (debug_view == 2) c.rgb = lerp(c.rgb, float3(0, 1, 0) * peak, 0.6 * mask.Load(p).r);
    if (convert == 1)
    {
        const float3x3 bt2020_to_bt709 = float3x3(1.6605, -0.5876, -0.0728, -0.1246, 1.1329, -0.0083, -0.0182, -0.1006, 1.1187);
        c.rgb = mul(bt2020_to_bt709, pq_to_nits(c.rgb)) / 80.0;
    }
    else if (convert == 2)
    {
        c.rgb = srgb_to_linear(c.rgb);
    }
    return float4(c.rgb, 1.0);
}
// The overlay layer (kOverlay) over the warped picture: HSF's menu and overlay and ReShade's menu, drawn after ReShade's effects, stay where they were drawn.
// `warped` (t0) is the layer, `mask_count` (t3) its pixel count, `max_hud_pixels` the most it may cover (more: something else changed the picture, paste none).
float4 ps_paste(V i) : SV_Target
{
    const float4 o = warped.Load(int3(i.pos.xy, 0));
    if (o.a < 0.5 || mask_count[0] > max_hud_pixels) discard;
    return float4(o.rgb, 1.0);
}
)hlsl";

// The overlays of a real frame: its back buffer right after ReShade's effects (t0) against the same back buffer once ReShade drew its overlay (t1), HSF's menu and
// overlay included. u0: the pixels that differ, in the back buffer's own values, with alpha 1 (0 elsewhere). u1: how many there are (cleared before).
constexpr const char* kOverlay = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; };
Texture2D<float4> clean : register(t0);
Texture2D<float4> shown : register(t1);
RWTexture2D<float4> layer : register(u0);
RWByteAddressBuffer count : register(u1);
groupshared uint g_n;
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) g_n = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < size.x && id.y < size.y) {
        const int3 p = int3(id.xy, 0);
        const float4 s = shown.Load(p);
        const float3 d = abs(s.rgb - clean.Load(p).rgb);
        const bool on = max(d.r, max(d.g, d.b)) > 0.0;
        layer[id.xy] = float4(s.rgb, on ? 1.0 : 0.0);
        if (on) {
            uint unused;
            InterlockedAdd(g_n, 1, unused);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && g_n) {
        uint unused;
        count.InterlockedAdd(0, g_n, unused);
    }
}
)hlsl";

// Before the warp, on each picture it moves: the overlays ReShade drew into the real frame (HSF's menu and overlay with them) are also in the pictures frame
// generation made from it, so the warp would turn a copy of them while the layer stays still on top. Where the newest layer has overlay pixels, or within
// `reach` pixels of one, the picture after the effects (t0) replaces the picture being warped (t2). t1: the layer. u0: the result.
constexpr const char* kScrub = R2W_CS_RS R"hlsl(
cbuffer Params : register(b0) { uint2 size; int reach; uint unused; };
Texture2D<float4> clean : register(t0);
Texture2D<float4> layer : register(t1);
Texture2D<float4> picture : register(t2);
RWTexture2D<float4> dst : register(u0);
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= size.x || id.y >= size.y) return;
    const int2 last = int2(size) - 1;
    bool menu = false;
    for (int y = -reach; y <= reach; ++y)
        for (int x = -reach; x <= reach; ++x)
            menu = menu || layer.Load(int3(clamp(int2(id.xy) + int2(x, y), 0, last), 0)).a > 0.5;
    const int3 p = int3(id.xy, 0);
    dst[id.xy] = menu ? clean.Load(p) : picture.Load(p);
}
)hlsl";

#undef R2W_CS_RS

}  // namespace hsf::reflex2::shaders
