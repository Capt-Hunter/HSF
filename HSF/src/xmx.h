// XeMFG: HSF's second frame generation engine (HSF.ini FgEngine=xemfg, default dlssg). Intel's XeSS frame generation model makes the
// generated frames inside DLSS-G's own EvaluateFeature, so DLSS-G still presents, paces and runs Reflex, and every HSF route that feeds
// DLSS-G (in game, bring-in, the helper for D3D11, DX9, 32-bit and Vulkan games) gets the same engine through one hook.
//
// Ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT, Copyright (c) 2026 ImDreamt), commit 8b854ff: src/addons/mfgunlock/xmx_hook.hpp,
// xmx_generator.hpp, xmx_policy.hpp and tag_states.hpp. The licence is in third_party/mfgadaunlock/LICENSE and THIRD_PARTY_NOTICES.md.
//
// libxess_fg.dll 1.3.1.78 and libxell.dll sit in HSF_streamline (or next to HSF.ini, the game's folder). Anything
// missing or of another build: no hook, plain DLSS-G, and Snapshot says why. The hook is on NVIDIA's NGX (_nvngx.dll), so NVIDIA's own generation keeps
// working and the engine can change while the game runs; when XeFG cannot work, DLSS-G makes the frames. Only where NGX cannot be hooked does the hook go into
// nvngx_dlssg.dll, as before: that ends NVIDIA's own generation in that process, and a frame XeFG cannot make then repeats the real one: never black.
#pragma once

#include <windows.h>

#include <array>
#include <cstdint>

namespace hsf::xmx {

using LogFunction = void (*)(const char* text);

// Once per process; later calls change nothing (SetWanted changes the engine). wanted: HSF.ini FgEngine=xemfg. intel_folder: the game's folder
// (next to HSF.ini). libxess_fg.dll and libxell.dll are looked for in its HSF_streamline first, then in it.
// HSF.ini XemfgTensor (xmx_tensor.h) is read here.
void Configure(bool wanted, const wchar_t* intel_folder, LogFunction log);
// HSF.ini XemfgTensor, the menu's XEMFG RUNS ON: 0 shaders, 1 the tensor cores (default, and for any other value: 2 was AUTO up to 0.12). HSF never
// switches by itself. The picture is the same on both. Any thread, applies at the next real frame.
constexpr int RUNS_ON_SHADERS = 0, RUNS_ON_TENSOR = 1;
inline int RunsOnFromIni(const wchar_t* ini_path) {
  return GetPrivateProfileIntW(L"HSF", L"XemfgTensor", RUNS_ON_TENSOR, ini_path) == RUNS_ON_SHADERS ? RUNS_ON_SHADERS : RUNS_ON_TENSOR;
}
void SetRunsOn(int runs_on);
// The menu's FG ENGINE while the game runs: true for XeMFG. Applies at the next real frame. False when it cannot be changed in this process
// (Status::live false and XeMFG already in). The first switch to XeMFG loads Intel's files and sets it up, which takes a moment.
bool SetWanted(bool wanted);
// For a feature made before XeMFG's hooks: which NGX feature the handle is, -1 not known (ngx_input.h FeatureOf). Null where nothing else watches NGX.
using HandleFeatureFunction = int (*)(const void* handle);
void SetHandleFeature(HandleFeatureFunction feature);
// From a frame loop of the process that runs DLSS-G (the add-on's present, the helper's presenter). Accepts generator copies found in the background. Does nothing unless Configure asked for XeMFG and the preflight passed.
void Poll();
// Unsubscribe before the add-on unloads.
void StopDiscovery();

// HSF.ini FgEngine's value: true for xemfg (any case), false for anything else (dlssg, empty, unknown).
bool WantedFromIni(const wchar_t* ini_path);

struct Status {
  bool wanted = false;      // FgEngine=xemfg
  bool preflight = false;   // the Intel files are there and of the supported build
  int hooked = 0;           // above 0: XeMFG is wanted and in place. 0 while DLSS-G makes the frames, also because XeMFG failed (`failure`)
  bool live = true;         // the engine can be switched while the game runs (the hook is on NGX, or not in yet)
  bool more_after_restart = false;  // 3x to 6x need a restart with XeMFG picked (mfg_unlock.h ShutForXemfg); filled in by who shows or sends the status
  bool generating = false;  // XeFG made a frame in the last 2 s
  uint32_t max_frames = 1;  // generated frames per real frame this model makes (1 = 2x, Intel's own model)
  bool published = false;   // the model was set up (at XeFG's first context): `model` says how
  char failure[160] = "";   // why XeMFG is not running, or empty
  char model[160] = "";     // once published: where the 3x-6x programs came from, or why it stays at 2x
  // XeFG's network on the RTX tensor cores (xmx_tensor.h). OFF: they cannot be used, tensor_why says why. MEASURING, SLOWER: they are
  // on, and HSF is timing both, or found the shaders faster here (advice only). SHADERS: the player picked them.
  enum Tensor { TENSOR_WAITING = 0, TENSOR_ON = 1, TENSOR_OFF = 2, TENSOR_MEASURING = 3, TENSOR_SLOWER = 4, TENSOR_SHADERS = 5 };
  int tensor = TENSOR_WAITING;
  float tensor_ms = 0, shader_ms = 0;  // the test's answer: GPU time of a generated frame on each, or 0
  char tensor_why[120] = "";    // why it runs as plain shaders instead, or empty
};
Status Snapshot();

// Generated frames per real frame to ask DLSS-G for when the player picked `picked`: never more than XeMFG's model makes, once XeMFG runs and
// its model is known. Extra ones would only repeat the last frame and take their share of the FPS cap.
constexpr uint32_t FramesToAsk(uint32_t picked, const Status& status) {
  if (picked == 0) picked = 1;
  const uint32_t most = status.max_frames == 0 ? 1 : status.max_frames;
  return status.hooked > 0 && status.published && picked > most ? most : picked;
}

// The D3D12 state each resource had when it was tagged for Streamline (from MFGAdaUnlock's tag_states.hpp). DLSS-G hands NGX a tag valid
// until present in that state; a resource Streamline copied (a tag valid only now) arrives in COPY_DEST. Filled by HSF's own tags and the
// game's (sl_game.cpp), read by XeMFG's copies. Header-only, so every target that tags can record without linking xmx.cpp.
namespace tagstates {
struct Entry {
  const void* resource = nullptr;
  uint32_t state = 0;
};
inline SRWLOCK g_lock = SRWLOCK_INIT;
inline std::array<Entry, 32> g_entries{};
inline uint32_t g_next = 0;
inline void Record(const void* resource, uint32_t state) {
  if (resource == nullptr) return;
  AcquireSRWLockExclusive(&g_lock);
  Entry* slot = nullptr;
  for (auto& entry : g_entries)
    if (entry.resource == resource) slot = &entry;
  if (slot == nullptr) slot = &g_entries[g_next++ % g_entries.size()];
  *slot = {resource, state};
  ReleaseSRWLockExclusive(&g_lock);
}
inline uint32_t StateOf(const void* resource, uint32_t fallback) {
  uint32_t state = fallback;
  AcquireSRWLockShared(&g_lock);
  for (const auto& entry : g_entries)
    if (resource != nullptr && entry.resource == resource) state = entry.state;
  ReleaseSRWLockShared(&g_lock);
  return state;
}
}  // namespace tagstates

}  // namespace hsf::xmx
