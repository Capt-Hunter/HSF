// ANR FG: Apex Compute's neural frame generation as HSF's third engine (HSF.ini FgEngine=anr). The player brings its files (anr_files.h). It is a stand-in for NVIDIA's
// nvngx_dlssg.dll and takes the same calls, so HSF hands it DLSS-G's own ones from the hook on NGX (xmx.cpp RuntimeCall): DLSS-G still presents, paces and runs Reflex.
//
// ANR works on a Vulkan device of its own beside the game's, and its picture is written once the command list it was asked on has been submitted. DLSS-G only copies
// the picture on a later list, so that is in time; nothing of HSF's may read it on the same list.
// How to talk to the DLL was worked out by Bish-Mikh (github.com/Bish-Mikh/HSF, PolyForm Noncommercial).
#pragma once

#include <windows.h>

#include <d3d12.h>

#include <atomic>
#include <cstdint>
#include <string>

#include "ngx_input.h"

namespace hsf::anr {

using LogFunction = void (*)(const char* text);

// Once. game_folder: where HSF.ini is.
void Configure(const wchar_t* game_folder, LogFunction log);
// ANR's files are there. Looked for again until they are.
bool Preflight();
// At the first generated frame of each real one: true when ANR is set up for these pictures. False while it is not: the first call starts that in the background (it
// takes from half a second to several), and DLSS-G makes the frames meanwhile. A new size or format does the same. Also false once it has failed.
bool Ready(ID3D12GraphicsCommandList* list, const ngx::Parameter* params);
// One generated frame, onto the list. restart: ANR has not seen the frames before this one. False when ANR refused.
bool Evaluate(ID3D12GraphicsCommandList* list, const ngx::Parameter* params, bool restart);

// ANR made a frame in the last quarter of a second. Any thread. Here, so that sl_game.cpp needs nothing else of ANR's.
constexpr ULONGLONG MAKING_MS = 250;
inline std::atomic<ULONGLONG> g_made_at{0};
inline bool Making() {
  const ULONGLONG made = g_made_at.load(std::memory_order_relaxed);
  return made != 0 && GetTickCount64() - made < MAKING_MS;
}

struct Status {
  bool preflight = false;
  bool starting = false;    // being set up in the background
  bool ready = false;       // set up
  bool failed = false;      // gave up for this run
  uint32_t max_frames = 5;  // generated frames per real one ANR says it makes
  std::string failure;
};
Status Snapshot();
// The player picked ANR again: a failure from before is forgotten.
void TryAgain();

}  // namespace hsf::anr
