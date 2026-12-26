#pragma once
// A camera for the warp in a game that gives none: HSF's own Streamline route (sl_bring.h), where the game has no Streamline and so no slSetConstants.
// The warp only needs to know how the camera turned between the frame on screen and now. In a game turned with the mouse that turn follows the mouse counts,
// so each frame's camera is the mouse counts at its Reflex input marker times the game's sensitivity. The sensitivity is measured from the optical flow HSF
// already reads (LaunchPad): how far the middle of the picture moved between two frames against how far the mouse moved between them. While the mouse moves
// and the picture does not (a menu with its own cursor), the camera stands still, and the warp then pauses as it does for such menus in other games.
// Turns made without the mouse (a gamepad) are not seen yet. No depth and no position: the warp turns the picture only.
#include <cstdint>

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;

namespace hsf::reflex2::flowcam {

// Once a real frame, on the present thread, after the effects that made the flow and before the warp. Native objects; `motion` and `depth` (R32_FLOAT) are
// readable as shader resources on `queue`, a direct queue, and may differ in size. `scale`: DLSS-G's mvecScale for `motion`. `index`: the frame's token index.
// `area`: the part of both in use (x, y, width, height; the game's upscaler), nullptr or zero size for the whole of each.
// `motion` or `depth` nullptr: no flow this frame; the camera still follows the mouse with the sensitivity measured so far.
void Frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* motion, ID3D12Resource* depth, const float scale[2], bool depth_inverted,
           uint32_t index, uint32_t width, uint32_t height, const uint32_t area[4] = nullptr);

// True while HSF's flow camera runs (a frame in the last half second) and has no sensitivity yet: neither measured nor saved from an earlier session of this
// game. The warp then pauses: until then it would turn the picture with a guessed sensitivity even in a menu with the game's own cursor (2026-12-20, RE
// Village title screen, cutscenes and pause menu). Measuring takes a second or two of turning the camera, once per game.
bool Learning();

// Drops device-owned GPU resources and resets transient frame matching state on device teardown or stop.
void Reset();

}  // namespace hsf::reflex2::flowcam
