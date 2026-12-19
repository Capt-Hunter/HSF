// Reflex 2 for HSF: NVIDIA's Frame Warp (nvngx_latewarp.dll) on every picture a Direct3D 12 game shows, real and generated. Each picture is turned to where the
// camera is by the time the card runs the warp, right before it goes to the screen, with the HUD kept in place. The game's own Streamline gives the camera, the depth
// and the picture without its HUD, so it runs on the in-game route only (sl_game.h). The warp itself is in warp.cpp, ported from Reflex2Warp.
// NVIDIA's DLL is not part of HSF and never ships with it: the player puts their own in the folder of the game's Streamline.
#pragma once

#include <cstdint>

namespace reshade::api {
struct command_list;
struct command_queue;
struct device;
struct swapchain;
}  // namespace reshade::api

namespace hsf::reflex2 {

// From DllMain, on the in-game route. ini_path: HSF.ini, which keeps the measured mouse sensitivity. helper_folder: HSF_streamline, whose helper reads the mouse.
// Nothing is hooked and no process started before the first SetEnabled(true).
void Start(const wchar_t* ini_path, const wchar_t* helper_folder);
// Every present, on the thread that presents.
void SetEnabled(bool on);
// The same: frame generation is switched on. The warp then starts together with it and not before (FgWait in frame_generation.h).
void SetFrameGeneration(bool wanted);
// The add-on is unloaded while the game goes on.
void Stop();

// ReShade's events, on the in-game route.
void RegisterEvents();  // those of the search for the HUD (hud_capture.h)
void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swap);
void OnDestroySwapchain(reshade::api::swapchain* swap);
void OnDestroyDevice(reshade::api::device* dev);
void OnInitCommandList(reshade::api::command_list* list);
// HSF's HUD finder (hsf_addon.cpp): the picture right after the game's HUD draw, which it tagged as HUD-less just before. `d3d12_state`: the
// texture's D3D12_RESOURCE_STATES at this point of the list. For the HUD mask with frame generation (Warp::capture_with_hud).
void CaptureWithHud(void* native_d3d12_list, uint64_t texture, uint32_t d3d12_state, uint32_t width, uint32_t height);

struct Status {
  enum State {
    NOT_HERE,  // another route: the warp needs the game's own Streamline
    NO_DLL,    // nvngx_latewarp.dll is in none of the places NGX looks
    OFF,
    WAITING,   // on, and nothing warped yet: the game has not sent all it needs
    PAUSED,    // on, and held for a menu, a cutscene or another window in front
    FAILED,    // NGX refused it
    RUNNING,
  };
  State state = NOT_HERE;
  // What it was when last not paused: opening ReShade's menu pauses the warp, so the menu shows this. WAITING before the first picture.
  State playing = WAITING;
  char why[256] = "";          // for `playing` WAITING and FAILED, in words
  bool hud_moves = false;      // while `playing` RUNNING: no picture without the HUD was found, so the HUD turns with the picture
  wchar_t folder[260] = L"";   // where the player puts the DLL
};
Status Snapshot();

}  // namespace hsf::reflex2
