#pragma once
// Ported from Reflex2Warp v0.6.1's hud_capture by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// Finds the moment a Direct3D 12 game has finished its 3D picture but not yet drawn its HUD, and copies the picture then. That copy is the HUD-less picture the warp
// needs to keep the HUD still, for a game that hands Streamline none (most do only while their own frame generation is on).
//
// Watched with ReShade's command list events, four patterns:
//  * the game draws or copies its picture onto the back buffer, then its HUD with alpha blending: the back buffer is copied before the first HUD draw;
//  * the game finishes its picture in a texture of its own and copies that onto the back buffer: once that texture is known, it is copied before the first
//    alpha-blended draw into it;
//  * the game draws its HUD into a layer of its own, cleared to transparent, and merges it with the picture (The Witcher 3; HSF's addition): the picture is copied
//    once both are ready to be read;
//  * the game composites the HUD with compute shaders: the texture is copied when it turns from a render target into an unordered-access resource.
// Draws with depth testing are never taken for HUD draws, and nothing is copied inside a render pass (right before one that keeps the picture, it is).
//
// Changed for HSF: frames are counted by the game's own frame numbers (its Streamline tags or Reflex markers), not by presents, as frame generation presents several
// pictures for each. And with frame generation the game draws into Streamline's stand-ins for the back buffers: those are known by the game making them ready to show.
//
// Where nothing is found, what one frame does with screen-sized textures goes to HSF.log, so it can be read from a player's log.
#include <cstdint>
#include <mutex>

#include "hud_start.h"

namespace hsf::reflex2::hud {

void RegisterEvents();  // with ReShade's events, from the start of the run: pipelines are only described as the game makes them

// Present thread, before the warp. hud_missing: pictures are being warped with no HUD-less picture. After a few seconds of that, two frames go to HSF.log, once a run.
void AtPresent(bool hud_missing);

// Where the game starts to draw its HUD onto a picture in its own colours (hud_start.h). The game's recording threads tell it the draws, the warp tells it the scores.
extern HudStart g_start;
extern std::mutex g_start_mutex;

}  // namespace hsf::reflex2::hud
