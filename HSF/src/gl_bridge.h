// OpenGL games: the bridge from the game's OpenGL context to a Direct3D 11 device of HSF's own on the same GPU, like vk_bridge.h for Vulkan.
// HSF's D3D11 device makes shared textures (NT handles) and a shared fence; the game's context imports them (GL_EXT_memory_object_win32 and
// GL_EXT_semaphore_win32). Each frame, at ReShade's present, the game's context copies the finished frame, the flow and HSF.fx's depth copy
// into a free set and signals the fence. D3D11 waits for it on the GPU, so the set goes to DLSS-G in the frame it was made, with no CPU wait.
// Which way up: the window's own buffer has its bottom row first, so it is turned over on the way. ReShade's textures (effects, and the picture
// effects draw into) already have their top row first, as Direct3D wants.
// Every OpenGL function comes from the system's opengl32.dll, not from the one next to the game: that one is ReShade, which turns calls into its
// events, so every other add-on would see HSF's own work as the game's (the same reason as ReShade's command list in vk_bridge.cpp).
#pragma once

#include <reshade.hpp>

#include <d3d11.h>

#include <cstddef>
#include <cstdint>

#include "vk_bridge.h"

namespace hsf::gl {

constexpr uint32_t WINDOW_TARGET = 0x8218;  // GL_FRAMEBUFFER_DEFAULT: the window's own buffer

// An OpenGL picture, as ReShade names them: WINDOW_TARGET, or a texture target and the texture's name. object 0 = none.
struct Source {
  uint32_t target = 0, object = 0;
  uint32_t width = 0, height = 0, samples = 1;
  reshade::api::format format = reshade::api::format::unknown;
};
Source SourceOf(reshade::api::device* device, reshade::api::resource resource);

// All on the game's present thread, with its context current.
// Makes HSF's D3D11 device on the GPU of the current context. `owner` names the game's device (ReShade's), for Follows. True if it is there
// (also when it already was for this owner); false, and why in `error`, if not.
bool Start(const void* owner, char* error, size_t error_size);
// Frees everything, the D3D11 device too. The OpenGL objects are deleted only while the context that made them is current, else left to it.
void Stop();
ID3D11Device* Device();  // HSF's D3D11 device, nullptr before Start
bool Follows(const void* owner);
bool SameFrame();  // false: the driver has no shared fences, and the game thread waits for its copies instead

// The same meaning as in vk_bridge.h.
void BridgeHudless(const Source& picture);
hsf::vk::Frame Bridge(const Source& picture, const Source& motion, const Source& depth);
void Handed(const hsf::vk::Frame& frame);
hsf::vk::Stats TakeStats();

// The DXGI format a copy of the window's buffer goes into, or DXGI_FORMAT_UNKNOWN. OpenGL names channels, not bytes, so BGRA and RGBA windows are
// the same here.
DXGI_FORMAT ToDxgi(reshade::api::format format);
// The game's wglSwapInterval, 0 = no V-Sync.
int SwapInterval();
// For tests\gl_bridge_test.cpp: the next `count` frames are not signalled, as if the game's GPU had lost them.
void LoseSignals(int count);

}  // namespace hsf::gl
