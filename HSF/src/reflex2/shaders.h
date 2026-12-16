#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE), which builds on Warp Lab and
// reflex2-framewarp-reshade by chasmlol (MIT). Only its "in the game's frames" mode is here: no presenter and no overlay window. The layout and names are kept
// close to the original, so that its fixes can be taken over.
// HLSL for the add-on's own small passes, compiled at start-up with d3dcompiler_47.dll (shader model 5.1,
// root signatures declared in the shaders).

namespace hsf::reflex2::shaders {

#define R2W_CS_RS                                                                                          \
    "#define RS \"RootConstants(num32BitConstants=32, b0), DescriptorTable(SRV(t0, numDescriptors=4)), " \
    "DescriptorTable(UAV(u0, numDescriptors=4))\"\n"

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
constexpr const char* kCoverage = R2W_CS_RS R"hlsl(
// mode 0: regular UI layer, 1: FG difference mask, 2: UI colour/alpha, 3: UI alpha.
cbuffer Params : register(b0) { uint2 size; float threshold; uint radius; uint mode; uint3 unused; };
Texture2D<float4> frame : register(t0);
Texture2D<float4> hudless : register(t1);
Texture2D<float4> tagged_ui : register(t2);
RWTexture2D<float4> ui : register(u0);
RWByteAddressBuffer stats : register(u1);
RWTexture2D<float> coverage : register(u2);
groupshared uint g_count;
[RootSignature(RS)]
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) g_count = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < size.x && id.y < size.y)
    {
        const int r = (int)radius;
        const int2 hi = int2(size) - 1;
        float a = 0;
        [loop] for (int y = -r; y <= r; ++y)
        {
            [loop] for (int x = -r; x <= r; ++x)
            {
                const int2 p = clamp(int2(id.xy) + int2(x, y), int2(0, 0), hi);
                [branch] if (mode >= 2) {
                    const float4 sample_ui = tagged_ui.Load(int3(p, 0));
                    if ((mode == 3 ? sample_ui.r : sample_ui.a) > 0.01) a = 1;
                } else {
                    const float3 c = frame.Load(int3(p, 0)).rgb;
                    const float3 h = hudless.Load(int3(p, 0)).rgb;
                    const float3 d = abs(c - h);
                    const float scale = max(1.0, max(h.r, max(h.g, h.b)));  // relative above 1 (scRGB HDR)
                    if (max(d.r, max(d.g, d.b)) > threshold * scale) a = 1;
                }
            }
        }
        if (mode == 0)
            ui[id.xy] = float4(frame.Load(int3(id.xy, 0)).rgb * a, a);
        else
            coverage[id.xy] = a;
        if (a > 0) InterlockedAdd(g_count, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && g_count) stats.InterlockedAdd(0, g_count);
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
Texture2D<float> mask : register(t2);
Buffer<uint> mask_count : register(t3);
Texture2D<float> previous_mask : register(t4);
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
        const float2 reflected = 2.0 * clamp(from.xy, -limit, limit) - from.xy;
        const float4 back = mul(float4(reflected, from.zw), from_drawn);
        const float2 centre = clamp((back.xy / max(back.w, 1e-6) * float2(0.5, -0.5) + 0.5) * size, 0.5, size - 0.5);
        const float2 delta = centre - at;
        const float2 span = delta * min(0.2 * strength, 32.0 / max(length(delta), 1.0));
        float3 sum = 0.0;
        float weight = 0.0;
        [unroll] for (int i = 0; i < 8; ++i)
        {
            const float2 q = centre + span * ((i + 0.5) * 0.25 - 1.0);
            const int3 k = int3(clamp(q, 0.0, size - 1.0), 0);
            const float w = all(q >= 0.0) && all(q < size) && ui.Load(k).a <= 0.001 && mask.Load(k) < 0.5 ? 1.0 : 0.0;
            sum += warped.Load(k).rgb * w;
            weight += w;
        }
        // A short reflection can land entirely on the HUD. Look a little further inward.
        [branch] if (weight == 0.0)
        {
            const int3 k = int3(clamp(centre + 2.0 * delta / max(length(delta), 1.0), 0.0, size - 1.0), 0);
            weight = ui.Load(k).a <= 0.001 && mask.Load(k) < 0.5 ? 1.0 : 0.0;
            sum = warped.Load(k).rgb;
        }
        if (back.w > 1e-6 && weight > 0.0 && ui.Load(int3(p, 0)).a <= 0.001 && mask.Load(int3(p, 0)) < 0.5)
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
    float a = 0;
    [branch] if (mask_count[mask_slot] <= max_hud_pixels)
        a = mask.Load(p);
    else if ((mask_flags & 1) && mask_count[mask_slot ^ 1] <= max_hud_pixels)
        a = previous_mask.Load(p);
    else if (mask_flags & 2) {
        // Both candidates failed. Keep this picture stationary for every repeat.
        // Neither the mismatched scene nor the previous frame should be visible.
        Composed original;
        original.color = original.ui = float4(m.rgb, 1.0);
        return original;
    }
    const float3 under = ui.Load(p).rgb;
    Composed o;
    o.color = float4(lerp(m.rgb, under, a), 1.0);
    o.ui = float4(m.rgb * a, a);
    return o;
}
[RootSignature(RS)]
float4 ps_main(V i) : SV_Target
{
    const int3 p = int3(i.pos.xy, 0);
    float4 c = warped.Load(p);
    c.rgb = edge_smear(p.xy, c.rgb);
    const float peak = max(1.0, max(c.r, max(c.g, c.b)));
    if (debug_view == 1) c.rgb = lerp(c.rgb, float3(1, 0, 1) * peak, 0.6 * ui.Load(p).a);
    else if (debug_view == 2) c.rgb = lerp(c.rgb, float3(0, 1, 0) * peak, 0.6 * mask.Load(p));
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
)hlsl";

#undef R2W_CS_RS

}  // namespace hsf::reflex2::shaders
