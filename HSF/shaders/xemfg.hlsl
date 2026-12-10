// The eight GPU programs XeMFG's 3x to 6x needs that are not in Intel's libxess_fg.dll in any form (src/xmx_model.cpp). The other 46 keys
// are made from Intel's own programs while running. Written for HSF from what each stage reads and writes; dashdogy's MFG Unlocker (MIT)
// was the reference the results are compared with, byte for byte.
// Compiled by tools/build_xmx_shaders.py into src/xmx_shaders.inc: run it after every change here.
//
// Buffers that hold a picture have one padding row on top, hence the "+ 1" on y where it is read or written.

#if defined(UPSCALE_CONVOLUTION)

// The network's last stages: every input pixel becomes 2x2 output pixels. The input is signed bytes, four to a word; WORDS words are summed
// against their weights for each of CHANNELS outputs at each of the four output pixels, then scaled back to a signed byte.
cbuffer Constants : register(b0) {
  uint2 input_size;
  uint2 output_pitch;
  uint2 output_size;
  uint unused;
  int scale;
  uint shift;
};
#if WORDS == 56
Texture2DArray<uint2> features : register(t0);
static const uint kWordsPerSlice = 2;
#else
Texture2DArray<uint4> features : register(t0);
static const uint kWordsPerSlice = 4;
#endif
StructuredBuffer<uint> weights : register(t1);
StructuredBuffer<int4> bias : register(t2);
RWByteAddressBuffer result : register(u0);

uint ToByte(int sum) {
  const int limited = clamp(sum, -(1 << SUM_BITS), (1 << SUM_BITS) - 1);
  const int half_step = int(1) << ((shift + 31) & 31);
  return uint(clamp((limited * scale + half_step) >> (shift & 31), -128, 127)) & 0xFF;
}

[RootSignature("DescriptorTable(SRV(t0), UAV(u0)), DescriptorTable(SRV(t1), SRV(t2)), RootConstants(num32BitConstants = 9, b0)")]
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
  if (id.y * 2 >= output_size.y - 1) return;
  int4 sums[CHANNELS];
  uint c;
  [unroll] for (c = 0; c < CHANNELS; ++c) sums[c] = bias[c];
  [loop] for (uint word = 0; word < WORDS; ++word) {
    const uint packed = features.Load(int4(id.x, id.y + 1, word / kWordsPerSlice, 0))[word % kWordsPerSlice];
    [unroll] for (c = 0; c < CHANNELS; ++c) {
      [unroll] for (uint corner = 0; corner < 4; ++corner)
        sums[c][corner] = dot4add_i8packed(packed, weights[word * 12 + c * 4 + corner], sums[c][corner]);
    }
  }
  [unroll] for (uint corner = 0; corner < 4; ++corner) {
    uint texel = 0;
    [unroll] for (c = 0; c < 4; ++c) texel |= (c < CHANNELS ? ToByte(sums[c % CHANNELS][corner]) : ToByte(0)) << (c * 8);
    const uint2 at = id.xy * 2 + uint2(corner & 1, corner >> 1);
    result.Store((at.y * output_pitch.x + at.x) * 4, texel);
  }
}

#elif defined(WARP_BYTES)

// Two signed-byte channels into one word: x as it stands at this pixel, y read where the flow points, bilinear.
cbuffer Constants : register(b0) {
  uint2 size;
  uint2 pitch;
};
Texture2D<int2> source : register(t0);
ByteAddressBuffer flow : register(t1);
RWByteAddressBuffer result : register(u0);

float Second(int2 at) { return float(source.Load(int3(clamp(at, int2(0, 0), int2(size) - 1), 0)).y); }
uint ToByte(float v) { return uint(clamp(int(v), -128, 127)) & 0xFF; }

[RootSignature("DescriptorTable(SRV(t0), SRV(t1), UAV(u0)), RootConstants(num32BitConstants = 4, b0)")]
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const uint cell = (id.y + 1) * pitch.x + id.x;
  const uint halves = flow.Load(cell * 8);
  const float2 move = float2(f16tof32(halves), f16tof32(halves >> 16));
  const int2 corner = int2(id.xy) + int2(floor(move));
  const float2 part = frac(move);
  const float top = lerp(Second(corner), Second(corner + int2(1, 0)), part.x);
  const float bottom = lerp(Second(corner + int2(0, 1)), Second(corner + int2(1, 1)), part.x);
  result.Store(cell * 4, ToByte(float(source.Load(int3(id.xy, 0)).x)) | ToByte(lerp(top, bottom, part.y)) << 8);
}

#else

// Resizing a motion field, bilinear, to 16-bit floats (the programs differ in where the field comes from and how it is scaled).
cbuffer Constants : register(b0) {
  uint2 input_pitch;
  uint2 input_size;
  uint2 output_pitch;
  uint2 output_size;
#if defined(RESIZE_HALVES)
  uint2 input_offset;
#endif
  float2 input_per_output;
  float2 output_per_input;
#if !defined(RESIZE_HALVES)
  uint previous_pitch;
#endif
};
ByteAddressBuffer source : register(t0);

#if defined(ADD_PREVIOUS)
ByteAddressBuffer previous : register(t1);
RWByteAddressBuffer result : register(u0);
#define SIGNATURE "DescriptorTable(SRV(t0), SRV(t1), UAV(u0)), RootConstants(num32BitConstants = 13, b0)"
#elif defined(RESIZE_HALVES)
RWByteAddressBuffer result : register(u0);
#define SIGNATURE "DescriptorTable(SRV(t0), UAV(u0)), RootConstants(num32BitConstants = 14, b0)"
#else
RWByteAddressBuffer result : register(u0);
#define SIGNATURE "DescriptorTable(SRV(t0), UAV(u0)), RootConstants(num32BitConstants = 13, b0)"
#endif

// A 16-bit float's bits, the nearest one, halfway away from zero (f32tof16 may cut off instead). Too large for 16 bits: all ones.
uint Half(float v) {
  const uint sign = (asuint(v) >> 16) & 0x8000;
  const uint rounded = (asuint(v) & 0x7FFFFFFF) + 0x1000;
  if (rounded >= (144u << 23)) return sign | 0x7FFF;
  if (rounded >= (113u << 23)) return sign | ((rounded >> 13) - (112u << 10));
  const float steps = abs(v) * 16777216.0;  // below the smallest normal 16-bit float: steps of 2^-24
  return sign | (uint(steps) + (frac(steps) >= 0.5 ? 1 : 0));
}

// One input cell's values. Bytes: three signed bytes of a word. Halves: three 16-bit floats of an 8-byte cell.
float3 Cell(uint2 at) {
#if defined(RESIZE_HALVES)
  const uint address = ((at.y + input_offset.y) * input_pitch.x + at.x + input_offset.x) * 8;
  const uint first = source.Load(address), second = source.Load(address + 4);
  return float3(f16tof32(first), f16tof32(first >> 16), f16tof32(second));
#else
  const int word = int(source.Load((at.y * input_pitch.x + at.x) * 4));
  return float3((word << 24) >> 24, (word << 16) >> 24, (word << 8) >> 24);
#endif
}

[RootSignature(SIGNATURE)]
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= output_size)) return;
  const float2 at = max((float2(id.xy) - (output_per_input - 1.0) * 0.5) * input_per_output, 0.0);
  const uint2 near = uint2(floor(at)), last = input_size - 1;
  const float2 far_part = at - float2(near), near_part = float2(near + 1) - at;
  const uint2 a = min(near, last), b = min(near + 1, last);
  float3 value = Cell(a) * (near_part.x * near_part.y);
  value += Cell(uint2(b.x, a.y)) * (far_part.x * near_part.y);
  value += Cell(uint2(a.x, b.y)) * (near_part.x * far_part.y);
  value += Cell(b) * (far_part.x * far_part.y);
  value.xy *= VALUE_SCALE;
#if defined(ADD_PREVIOUS)
  const uint before = previous.Load(((id.y + 1) * previous_pitch + id.x) * 8);
  value.xy += float2(f16tof32(before), f16tof32(before >> 16));
#endif
#if defined(RESIZE_HALVES)
  const uint address = ((id.y + 1) * output_pitch.x + id.x) * 8;
#else
  const uint address = (id.y * output_pitch.x + id.x) * 8;
#endif
  result.Store(address, Half(value.x) | Half(value.y) << 16);
#if !defined(ADD_PREVIOUS)
  result.Store(address + 4, Half(value.z));
#endif
}

#endif
