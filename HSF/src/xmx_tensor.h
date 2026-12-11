// XeMFG on the tensor cores: most of XeFG's network programs run as CUDA kernels on an RTX card's tensor cores instead of as plain shaders.
// The output is the same, value for value, for less GPU time.
//
// Ported from MFG Unlocker by dashdogy (MIT, Copyright (c) 2026 Michael Robles), commit 7539537: source/native/xess/cuda/cuda_route.cpp,
// cuda_layers.h, and the kernels xefg_cuda_layers.cu and xefg_cuda_params.h (shaders/xemfg_tensor, unchanged). Licence:
// third_party/mfg-unlocker/LICENSE and THIRD_PARTY_NOTICES.md. HSF's changes: no lasting hooks. HSF calls XeFG itself, so XeFG's device and
// command list get a copy of their function table only while that call runs. One more program (aaf10e72) runs on its kernels, and three stay
// on shaders because they are faster there (8c1d7667, 51667b6d, f4aa535a).
//
// How: a pipeline XeFG makes is known by the SHA-256 of its program. When XeFG dispatches a known one, HSF records
// NvAPI_D3D12_LaunchCubinShader into the same command list instead, on the same descriptors. Anything missing or unexpected keeps XeFG's own
// Dispatch, so the worst case is XeMFG as it was. A fault inside NVIDIA's driver is caught and turns the tensor cores off for this run; a
// crash of the whole game turns them off at the next launch (safe_try.h, X1_tensor).
#pragma once

#include <windows.h>

#include <d3d12.h>

#include <cstdint>

namespace hsf::xmx::tensor {

using LogFunction = void (*)(const char* format, ...);

// Whether the tensor cores may be used, asked once when the first frame is about to be generated, and the note that they now are. In the
// game these are the safe-try marks; in the helper they go to the add-on, which sees a crash of the helper (dlssg_link.h).
struct Guard {
  bool (*allowed)() = nullptr;
  void (*begin)() = nullptr;
};
// Once, before XeFG's first context. wanted: HSF.ini XemfgTensor (default 1).
void Configure(bool wanted, const Guard& guard, LogFunction log);

// Around XeFG's Init, which makes its pipelines: the known ones are noted.
class InitScope {
 public:
  explicit InitScope(ID3D12Device* device);
  ~InitScope();
  InitScope(const InitScope&) = delete;
  InitScope& operator=(const InitScope&) = delete;

 private:
  ID3D12Device* device_ = nullptr;
};
// Around XeFG's Execute, which records one generated frame: known programs go to the tensor cores.
class ExecuteScope {
 public:
  ExecuteScope(ID3D12Device* device, ID3D12GraphicsCommandList* list);
  ~ExecuteScope();
  ExecuteScope(const ExecuteScope&) = delete;
  ExecuteScope& operator=(const ExecuteScope&) = delete;

 private:
  ID3D12GraphicsCommandList* list_ = nullptr;
};

struct Status {
  enum class State { waiting, on, off } state = State::waiting;
  char why[120] = "";      // why it is off, in plain words
  uint64_t launches = 0;   // programs run on the tensor cores so far
  uint64_t fallbacks = 0;  // known programs that ran as shaders all the same
};
Status Snapshot();

}  // namespace hsf::xmx::tensor
