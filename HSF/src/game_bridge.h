// The bridge a Vulkan or an OpenGL game uses. Both hand out the same kind of frames, so the add-on runs one route for the two of them
// (VkFrame, OnVkPresent in hsf_addon.cpp); this picks vk_bridge.h or gl_bridge.h.
#pragma once

#include "gl_bridge.h"
#include "vk_bridge.h"

namespace hsf::bridge {

using reshade::api::device_api;

inline bool Takes(device_api api) { return api == device_api::vulkan || api == device_api::opengl; }
inline bool OnGl() { return hsf::gl::Device() != nullptr; }

inline bool Start(reshade::api::device* device, char* error, size_t error_size) {
  return device->get_api() == device_api::opengl ? hsf::gl::Start(device, error, error_size) : hsf::vk::Start(device, error, error_size);
}
inline void Stop() {
  hsf::gl::Stop();
  hsf::vk::Stop();
}
inline ID3D11Device* Device() { return OnGl() ? hsf::gl::Device() : hsf::vk::Device(); }
inline bool SameFrame() { return OnGl() ? hsf::gl::SameFrame() : hsf::vk::SameFrame(); }
inline DXGI_FORMAT ToDxgi(device_api api, reshade::api::format format) {
  return api == device_api::opengl ? hsf::gl::ToDxgi(format) : hsf::vk::ToDxgi(format);
}
inline void BridgeHudless(reshade::api::command_queue* queue, reshade::api::resource picture, reshade::api::resource_usage state) {
  if (OnGl()) hsf::gl::BridgeHudless(hsf::gl::SourceOf(queue->get_device(), picture));
  else hsf::vk::BridgeHudless(queue, picture, state);
}
inline hsf::vk::Frame Bridge(reshade::api::command_queue* queue, reshade::api::resource picture, reshade::api::resource_usage state,
                             reshade::api::resource motion, reshade::api::resource depth) {
  if (!OnGl()) return hsf::vk::Bridge(queue, picture, state, motion, depth);
  reshade::api::device* const device = queue->get_device();
  return hsf::gl::Bridge(hsf::gl::SourceOf(device, picture), hsf::gl::SourceOf(device, motion), hsf::gl::SourceOf(device, depth));
}
inline void Handed(const hsf::vk::Frame& frame) {
  if (OnGl()) hsf::gl::Handed(frame);
  else hsf::vk::Handed(frame);
}
inline hsf::vk::Stats TakeStats() { return OnGl() ? hsf::gl::TakeStats() : hsf::vk::TakeStats(); }

}  // namespace hsf::bridge
