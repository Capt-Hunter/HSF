// See gl_bridge.h.
#include "gl_bridge.h"

#include <windows.h>

#include <GL/gl.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdio>

using Microsoft::WRL::ComPtr;
namespace api = reshade::api;

namespace hsf::gl {
namespace {

constexpr uint32_t SETS = 3;
// How long D3D11 may wait for a signal of the game's GPU that never comes before the safety net sends it.
constexpr ULONGLONG STUCK_MS = 2000;
// So many lost signals and the bridge gives up: something else is wrong, and each one is a freeze of two seconds.
constexpr int STUCK_LIMIT = 3;
// Without shared fences: how long the game thread may wait for its frame's copies. About one frame at 60 fps; a later one is skipped.
constexpr uint64_t CPU_WAIT_NS = 16000000;

// From the OpenGL registry; Windows' gl.h stops at OpenGL 1.1.
constexpr GLenum FORMAT_RGBA8 = 0x8058, FORMAT_RGB10_A2 = 0x8059, FORMAT_RGBA16F = 0x881A, FORMAT_RG16F = 0x822F, FORMAT_R32F = 0x822E;
constexpr GLenum TARGET_RENDERBUFFER = 0x8D41;
constexpr GLenum FRAMEBUFFER_SRGB = 0x8DB9, COLOR_ATTACHMENT0 = 0x8CE0, READ_FRAMEBUFFER = 0x8CA8, READ_FRAMEBUFFER_BINDING = 0x8CAA;
constexpr GLenum DEDICATED_MEMORY_OBJECT = 0x9581, HANDLE_TYPE_D3D11_IMAGE = 0x958B, HANDLE_TYPE_D3D12_FENCE = 0x9594, D3D12_FENCE_VALUE = 0x9595;
constexpr GLenum LAYOUT_GENERAL = 0x958D, DEVICE_LUID = 0x9599;
constexpr GLenum SYNC_GPU_COMMANDS_COMPLETE = 0x9117, ALREADY_SIGNALED = 0x911A, CONDITION_SATISFIED = 0x911C;
constexpr GLbitfield SYNC_FLUSH_COMMANDS = 1;
using SyncHandle = void*;

// The functions the bridge cannot do without.
#define HSF_GL_FUNCTIONS(X)                                                                                                      \
  X(void, GetUnsignedBytevEXT, (GLenum, GLubyte*))                                                                               \
  X(void, CreateMemoryObjectsEXT, (GLsizei, GLuint*))                                                                            \
  X(void, DeleteMemoryObjectsEXT, (GLsizei, const GLuint*))                                                                      \
  X(void, MemoryObjectParameterivEXT, (GLuint, GLenum, const GLint*))                                                            \
  X(void, ImportMemoryWin32HandleEXT, (GLuint, uint64_t, GLenum, void*))                                                         \
  X(void, TextureStorageMem2DEXT, (GLuint, GLsizei, GLenum, GLsizei, GLsizei, GLuint, uint64_t))                                 \
  X(void, CreateTextures, (GLenum, GLsizei, GLuint*))                                                                            \
  X(void, TextureStorage2D, (GLuint, GLsizei, GLenum, GLsizei, GLsizei))                                                         \
  X(void, CreateFramebuffers, (GLsizei, GLuint*))                                                                                \
  X(void, DeleteFramebuffers, (GLsizei, const GLuint*))                                                                          \
  X(void, BindFramebuffer, (GLenum, GLuint))                                                                                     \
  X(void, NamedFramebufferTexture, (GLuint, GLenum, GLuint, GLint))                                                              \
  X(void, BlitNamedFramebuffer, (GLuint, GLuint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))    \
  X(void, CopyImageSubData,                                                                                                      \
    (GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei))         \
  X(SyncHandle, FenceSync, (GLenum, GLbitfield))                                                                                 \
  X(GLenum, ClientWaitSync, (SyncHandle, GLbitfield, uint64_t))                                                                  \
  X(void, DeleteSync, (SyncHandle))
// Those only shared fences need.
#define HSF_GL_FENCE_FUNCTIONS(X)                                        \
  X(void, GenSemaphoresEXT, (GLsizei, GLuint*))                          \
  X(void, DeleteSemaphoresEXT, (GLsizei, const GLuint*))                 \
  X(void, ImportSemaphoreWin32HandleEXT, (GLuint, GLenum, void*))        \
  X(void, SemaphoreParameterui64vEXT, (GLuint, GLenum, const uint64_t*)) \
  X(void, SignalSemaphoreEXT, (GLuint, GLuint, const GLuint*, GLuint, const GLuint*, const GLenum*))
// OpenGL 1.1: opengl32.dll's own exports.
#define HSF_GL_OLD_FUNCTIONS(X)                     \
  X(GLenum, GetError, (void))                       \
  X(void, GetIntegerv, (GLenum, GLint*))            \
  X(void, Enable, (GLenum))                         \
  X(void, Disable, (GLenum))                        \
  X(GLboolean, IsEnabled, (GLenum))                 \
  X(void, ReadBuffer, (GLenum))                     \
  X(void, DeleteTextures, (GLsizei, const GLuint*)) \
  X(void, Flush, (void))

struct Functions {
#define DECLARE(result, name, args) result(APIENTRY* name) args = nullptr;
  HSF_GL_FUNCTIONS(DECLARE)
  HSF_GL_FENCE_FUNCTIONS(DECLARE)
  HSF_GL_OLD_FUNCTIONS(DECLARE)
#undef DECLARE
  HGLRC(WINAPI* GetCurrentContext)() = nullptr;
  int(WINAPI* GetSwapInterval)() = nullptr;
};

// One input of one set: a texture of HSF's D3D11 device and the same memory as an OpenGL texture.
struct Input {
  ComPtr<ID3D11Texture2D> texture;
  GLuint name = 0, memory = 0;
  uint32_t width = 0, height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

struct Set {
  Input color, motion, depth, hudless;
  bool has_motion = false, has_depth = false;
  uint64_t hudless_id = 0;  // the frame whose picture from before the overlays `hudless` holds (0 = none)
  uint64_t id = 0;          // the shared fence reaches this once the game's GPU finished this set's copies (0 = never written)
  uint64_t d3d_id = 0;      // HSF's D3D11 fence reaches this once D3D11 finished copying it to the helper (0 = nothing pending)
};

struct State {
  const void* owner = nullptr;
  Functions gl;
  HGLRC first_context = nullptr;  // the one Start ran on
  HGLRC context = nullptr;        // the one the framebuffers belong to (contexts can share textures, but not framebuffers)
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<ID3D11Device5> device11;
  ComPtr<ID3D11DeviceContext4> context11;
  ComPtr<ID3D11Fence> d3d_done;
  uint64_t d3d_next = 1;
  bool same_frame = false;
  ComPtr<ID3D11Fence> shared_fence;
  GLuint semaphore = 0;  // shared_fence on OpenGL's side
  GLuint read_frame = 0, draw_frame = 0, resolve_frame = 0;
  // A multisampled window's picture at one sample: one blit can average the samples or turn the picture over, not both.
  GLuint resolve = 0;
  uint32_t resolve_size[2] = {};
  DXGI_FORMAT resolve_format = DXGI_FORMAT_UNKNOWN;
  ULONGLONG stuck_since = 0;  // when the set Bridge wants first waited on a signal that has not come (0 = not waiting)
  int stuck_times = 0;
  int lose_signals = 0;  // LoseSignals
  bool dead = false;  // too many lost signals: no more frames
  uint64_t next_id = 1;
  Set sets[SETS];
  bool pending_hand = false;  // Bridge handed a set and Handed has not run yet
  uint64_t pending_d3d = 0;
  hsf::vk::Stats stats;
  char problem[200] = "";
};

State* g = nullptr;

void Problem(const char* text) {
  if (g == nullptr) return;
  std::snprintf(g->problem, sizeof(g->problem), "%s", text);
  ++g->stats.failed;
}

// The system's opengl32.dll, by its full path. It is in the process already: ReShade's copy next to the game passes calls on to it.
HMODULE SystemGl() {
  static const HMODULE module = [] {
    wchar_t path[MAX_PATH + 20];
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return HMODULE(nullptr);
    wcscat_s(path, L"\\opengl32.dll");
    return LoadLibraryW(path);
  }();
  return module;
}

// False if a function every bridge needs is missing.
bool Load(Functions& gl) {
  const HMODULE module = SystemGl();
  if (module == nullptr) return false;
  using GetProc = PROC(WINAPI*)(LPCSTR);
  const auto get = reinterpret_cast<GetProc>(GetProcAddress(module, "wglGetProcAddress"));
  gl.GetCurrentContext = reinterpret_cast<HGLRC(WINAPI*)()>(GetProcAddress(module, "wglGetCurrentContext"));
  if (get == nullptr || gl.GetCurrentContext == nullptr) return false;
  bool all = true;
#define LOAD(result, name, args) gl.name = reinterpret_cast<result(APIENTRY*) args>(get("gl" #name));
#define LOAD_OLD(result, name, args) gl.name = reinterpret_cast<result(APIENTRY*) args>(GetProcAddress(module, "gl" #name));
#define TEST(result, name, args) all = all && gl.name != nullptr;
  HSF_GL_FUNCTIONS(LOAD)
  HSF_GL_FENCE_FUNCTIONS(LOAD)
  HSF_GL_OLD_FUNCTIONS(LOAD_OLD)
  HSF_GL_FUNCTIONS(TEST)
  HSF_GL_OLD_FUNCTIONS(TEST)
#undef LOAD
#undef LOAD_OLD
#undef TEST
  gl.GetSwapInterval = reinterpret_cast<int(WINAPI*)()>(get("wglGetSwapIntervalEXT"));
  return all;
}

bool HasFenceFunctions(const Functions& gl) {
  bool all = true;
#define TEST(result, name, args) all = all && gl.name != nullptr;
  HSF_GL_FENCE_FUNCTIONS(TEST)
#undef TEST
  return all;
}

// Takes the errors the game left behind, so that the next GetError speaks of HSF's own calls. Bounded: a lost context reports one for ever.
void ClearErrors() {
  for (int i = 0; i < 16 && g->gl.GetError() != GL_NO_ERROR; ++i) {
  }
}

// Turns off what a blit depends on and the game may have set, and puts it back: the scissor box cuts it, sRGB conversion changes its colours.
class PlainBlits {
 public:
  PlainBlits() : scissor_(g->gl.IsEnabled(GL_SCISSOR_TEST) != GL_FALSE), srgb_(g->gl.IsEnabled(FRAMEBUFFER_SRGB) != GL_FALSE) {
    if (scissor_) g->gl.Disable(GL_SCISSOR_TEST);
    if (srgb_) g->gl.Disable(FRAMEBUFFER_SRGB);
  }
  ~PlainBlits() {
    if (scissor_) g->gl.Enable(GL_SCISSOR_TEST);
    if (srgb_) g->gl.Enable(FRAMEBUFFER_SRGB);
  }
  PlainBlits(const PlainBlits&) = delete;
  PlainBlits& operator=(const PlainBlits&) = delete;

 private:
  const bool scissor_, srgb_;
};

// The window's read buffer set to the back buffer, and put back. It is state of the window's framebuffer, so that one is bound meanwhile.
class ReadBackBuffer {
 public:
  ReadBackBuffer() {
    g->gl.GetIntegerv(READ_FRAMEBUFFER_BINDING, &bound_);
    if (bound_ != 0) g->gl.BindFramebuffer(READ_FRAMEBUFFER, 0);
    g->gl.GetIntegerv(GL_READ_BUFFER, &buffer_);
    if (buffer_ != GL_BACK) g->gl.ReadBuffer(GL_BACK);
  }
  ~ReadBackBuffer() {
    if (buffer_ != GL_BACK) g->gl.ReadBuffer(static_cast<GLenum>(buffer_));
    if (bound_ != 0) g->gl.BindFramebuffer(READ_FRAMEBUFFER, static_cast<GLuint>(bound_));
  }
  ReadBackBuffer(const ReadBackBuffer&) = delete;
  ReadBackBuffer& operator=(const ReadBackBuffer&) = delete;

 private:
  GLint bound_ = 0, buffer_ = GL_BACK;
};

GLenum ToGl(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return FORMAT_RGBA8;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return FORMAT_RGB10_A2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return FORMAT_RGBA16F;
    case DXGI_FORMAT_R16G16_FLOAT: return FORMAT_RG16F;
    case DXGI_FORMAT_R32_FLOAT: return FORMAT_R32F;
    // DXGI_FORMAT_R32G32_FLOAT is rejected by D3D11 with D3D11_RESOURCE_MISC_SHARED_NTHANDLE (E_INVALIDARG), so it stays unbridged.
    default: return 0;
  }
}

void Release(Input& input) {
  if (input.name != 0) g->gl.DeleteTextures(1, &input.name);
  if (input.memory != 0) g->gl.DeleteMemoryObjectsEXT(1, &input.memory);
  input = Input{};
}

// `input` is `width` x `height` in `format`, made again if not: a D3D11 texture with an NT handle, imported into OpenGL.
bool Fit(Input& input, uint32_t width, uint32_t height, DXGI_FORMAT format) {
  if (input.name != 0 && input.width == width && input.height == height && input.format == format) return true;
  Release(input);
  const GLenum gl_format = ToGl(format);
  if (gl_format == 0 || width == 0 || height == 0) {
    Problem("a picture's format is not bridged yet");
    return false;
  }
  const D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0,
                                  D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE};
  ComPtr<IDXGIResource1> shared;
  HANDLE handle = nullptr;
  if (FAILED(g->device11->CreateTexture2D(&desc, nullptr, &input.texture)) || FAILED(input.texture.As(&shared)) ||
      FAILED(shared->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))) {
    Problem("HSF's D3D11 device could not make a shared texture");
    input = Input{};
    return false;
  }
  const Functions& gl = g->gl;
  ClearErrors();
  gl.CreateMemoryObjectsEXT(1, &input.memory);
  const GLint dedicated = 1;
  gl.MemoryObjectParameterivEXT(input.memory, DEDICATED_MEMORY_OBJECT, &dedicated);
  // The driver knows a D3D11 texture's size from the handle; this one only has to be large enough for every format.
  gl.ImportMemoryWin32HandleEXT(input.memory, uint64_t{width} * height * 16, HANDLE_TYPE_D3D11_IMAGE, handle);
  gl.CreateTextures(GL_TEXTURE_2D, 1, &input.name);
  gl.TextureStorageMem2DEXT(input.name, 1, gl_format, static_cast<GLsizei>(width), static_cast<GLsizei>(height), input.memory, 0);
  CloseHandle(handle);  // the import does not take the handle over
  if (gl.GetError() != GL_NO_ERROR) {
    Problem("OpenGL could not import a shared texture of HSF's D3D11 device");
    Release(input);
    return false;
  }
  input.width = width;
  input.height = height;
  input.format = format;
  return true;
}

// The framebuffers the blits go through, for the context that is current now. Those of a context before stay with it.
void FollowContext() {
  const HGLRC now = g->gl.GetCurrentContext();
  if (now == g->context) return;
  g->context = now;
  GLuint names[3] = {};
  g->gl.CreateFramebuffers(3, names);
  g->read_frame = names[0];
  g->draw_frame = names[1];
  g->resolve_frame = names[2];
  if (g->resolve != 0) g->gl.DeleteTextures(1, &g->resolve);
  g->resolve = 0;
}

// Copies a picture into `to`, its top row first.
void CopyPicture(const Source& from, const Input& to) {
  const Functions& gl = g->gl;
  const GLint w = static_cast<GLint>(to.width), h = static_cast<GLint>(to.height);
  const PlainBlits plain;
  if (from.target == TARGET_RENDERBUFFER) return;
  gl.NamedFramebufferTexture(g->draw_frame, COLOR_ATTACHMENT0, to.name, 0);
  if (from.target != WINDOW_TARGET) {
    gl.NamedFramebufferTexture(g->read_frame, COLOR_ATTACHMENT0, from.object, 0);
    gl.BlitNamedFramebuffer(g->read_frame, g->draw_frame, 0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl.NamedFramebufferTexture(g->read_frame, COLOR_ATTACHMENT0, 0, 0);  // not kept: ReShade frees its texture when the window changes size
    return;
  }
  const ReadBackBuffer back;
  GLuint source = 0;
  if (from.samples > 1) {
    if (g->resolve == 0 || g->resolve_size[0] != to.width || g->resolve_size[1] != to.height || g->resolve_format != to.format) {
      if (g->resolve != 0) gl.DeleteTextures(1, &g->resolve);
      gl.CreateTextures(GL_TEXTURE_2D, 1, &g->resolve);
      gl.TextureStorage2D(g->resolve, 1, ToGl(to.format), w, h);
      gl.NamedFramebufferTexture(g->resolve_frame, COLOR_ATTACHMENT0, g->resolve, 0);
      g->resolve_size[0] = to.width;
      g->resolve_size[1] = to.height;
      g->resolve_format = to.format;
    }
    gl.BlitNamedFramebuffer(0, g->resolve_frame, 0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    source = g->resolve_frame;
  }
  gl.BlitNamedFramebuffer(source, g->draw_frame, 0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

// Copies one of ReShade's effect textures (flow, depth) into `to`, made to fit. False if there is none or it cannot go over.
bool CopyData(const Source& from, Input& to) {
  if (from.object == 0 || from.target != GL_TEXTURE_2D || from.samples > 1) return false;
  if (!Fit(to, from.width, from.height, hsf::vk::ToDxgi(from.format))) return false;
  g->gl.CopyImageSubData(from.object, GL_TEXTURE_2D, 0, 0, 0, 0, to.name, GL_TEXTURE_2D, 0, 0, 0, 0, static_cast<GLsizei>(from.width),
                         static_cast<GLsizei>(from.height), 1);
  return true;
}

// D3D11 finished with the set (nothing pending, or its fence passed).
bool FreeOnD3d(const Set& set) { return set.d3d_id == 0 || g->d3d_done->GetCompletedValue() >= set.d3d_id; }

// A shared D3D11 fence, imported into OpenGL as a semaphore. False (and nothing kept) if any step fails.
bool MakeShared() {
  if (!HasFenceFunctions(g->gl)) return false;
  ComPtr<ID3D11Fence> fence;
  HANDLE handle = nullptr;
  if (FAILED(g->device11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
      FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)))
    return false;
  ClearErrors();
  GLuint semaphore = 0;
  g->gl.GenSemaphoresEXT(1, &semaphore);
  g->gl.ImportSemaphoreWin32HandleEXT(semaphore, HANDLE_TYPE_D3D12_FENCE, handle);  // D3D11's fences are the same kind
  CloseHandle(handle);
  if (g->gl.GetError() != GL_NO_ERROR) {
    g->gl.DeleteSemaphoresEXT(1, &semaphore);
    return false;
  }
  g->shared_fence = fence;
  g->semaphore = semaphore;
  return true;
}

// The game's GPU signals the shared fence with `id` once it has made `set`'s copies; the textures are Direct3D's from there.
void SignalShared(const Set& set, uint64_t id) {
  if (g->lose_signals > 0) {
    --g->lose_signals;
    return;
  }
  GLuint textures[4];
  GLenum layouts[4];
  GLuint count = 0;
  const auto add = [&](const Input& input, bool written) {
    if (!written) return;
    textures[count] = input.name;
    layouts[count++] = LAYOUT_GENERAL;
  };
  add(set.color, true);
  add(set.motion, set.has_motion);
  add(set.depth, set.has_depth);
  add(set.hudless, set.hudless_id == id);
  g->gl.SemaphoreParameterui64vEXT(g->semaphore, D3D12_FENCE_VALUE, &id);
  g->gl.SignalSemaphoreEXT(g->semaphore, 0, nullptr, count, textures, layouts);
  g->gl.Flush();  // D3D11 would wait for ever on a signal that still sits in the driver's buffer
}

// No shared fences: waits on the CPU until the game's GPU has made the copies sent so far. True if it was in time.
bool WaitCopies() {
  LARGE_INTEGER start, end, rate;
  QueryPerformanceCounter(&start);
  const SyncHandle sync = g->gl.FenceSync(SYNC_GPU_COMMANDS_COMPLETE, 0);
  const GLenum result = sync != nullptr ? g->gl.ClientWaitSync(sync, SYNC_FLUSH_COMMANDS, CPU_WAIT_NS) : 0;
  if (sync != nullptr) g->gl.DeleteSync(sync);
  QueryPerformanceCounter(&end);
  QueryPerformanceFrequency(&rate);
  g->stats.wait_ms += static_cast<float>(static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(rate.QuadPart));
  ++g->stats.waits;
  const bool in_time = result == ALREADY_SIGNALED || result == CONDITION_SATISFIED;
  if (!in_time) ++g->stats.late;
  return in_time;
}

// Sends every signal OpenGL still owes D3D11, from a D3D11 device of its own: HSF's context stands behind the wait itself.
bool SignalForGl() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Device5> device5;
  ComPtr<ID3D11DeviceContext4> context4;
  ComPtr<ID3D11Fence> fence;
  HANDLE handle = nullptr;
  if (FAILED(D3D11CreateDevice(g->adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)) ||
      FAILED(device.As(&device5)) || FAILED(context.As(&context4)) ||
      FAILED(g->shared_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)))
    return false;
  const bool opened = SUCCEEDED(device5->OpenSharedFence(handle, IID_PPV_ARGS(&fence)));
  CloseHandle(handle);
  if (!opened || FAILED(context4->Signal(fence.Get(), g->next_id - 1))) return false;
  context->Flush();
  return true;
}

// Safety net. `set` is busy on D3D11's side; if that is because the game's GPU never signalled it (a lost context), D3D11 would wait for ever and
// frame generation would freeze. After STUCK_MS HSF sends the signal itself.
void Unstick(const Set& set) {
  if (!g->same_frame || g->shared_fence->GetCompletedValue() >= set.id) {
    g->stuck_since = 0;  // OpenGL's side is done: D3D11 is only slow
    return;
  }
  const ULONGLONG now = GetTickCount64();
  if (g->stuck_since == 0) {
    g->stuck_since = now;
    return;
  }
  if (now - g->stuck_since < STUCK_MS) return;
  g->stuck_since = 0;
  const bool freed = SignalForGl();
  g->dead = !freed || ++g->stuck_times >= STUCK_LIMIT;
  Problem(g->dead ? "the game's GPU keeps not signalling the shared fence; HSF takes no more frames until the game restarts"
                  : "the game's GPU did not signal the shared fence for 2 s; HSF let D3D11 go on");
}

}  // namespace

DXGI_FORMAT ToDxgi(api::format format) {
  switch (format) {
    case api::format::b8g8r8a8_typeless:
    case api::format::b8g8r8a8_unorm:
    case api::format::b8g8r8a8_unorm_srgb:
    case api::format::b8g8r8x8_typeless:
    case api::format::b8g8r8x8_unorm:
    case api::format::b8g8r8x8_unorm_srgb:
    case api::format::r8g8b8x8_unorm:
    case api::format::r8g8b8x8_unorm_srgb:
    case api::format::r8g8b8a8_typeless:
    case api::format::r8g8b8a8_unorm:
    case api::format::r8g8b8a8_unorm_srgb: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case api::format::b10g10r10a2_typeless:
    case api::format::b10g10r10a2_unorm:
    case api::format::r10g10b10a2_typeless:
    case api::format::r10g10b10a2_unorm: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case api::format::r16g16b16a16_typeless:
    case api::format::r16g16b16a16_float: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

Source SourceOf(api::device* device, api::resource resource) {
  Source s;
  if (resource.handle == 0) return s;
  const api::resource_desc desc = device->get_resource_desc(resource);
  if (desc.type != api::resource_type::texture_2d && desc.type != api::resource_type::surface) return s;
  // ReShade's handle: the target above bit 40, the object's name in the low 32.
  s.target = static_cast<uint32_t>(resource.handle >> 40);
  if (s.target == TARGET_RENDERBUFFER) return Source{};
  s.object = static_cast<uint32_t>(resource.handle & 0xFFFFFFFFu);
  s.width = desc.texture.width;
  s.height = desc.texture.height;
  s.samples = desc.texture.samples;
  s.format = desc.texture.format;
  return s;
}

bool Start(const void* owner, char* error, size_t error_size) {
  error[0] = '\0';
  if (g != nullptr && g->owner == owner) return true;
  Stop();
  const auto fail = [&](const char* what) {
    std::snprintf(error, error_size, "OpenGL bridge: %s", what);
    Stop();
    return false;
  };
  Functions gl;
  if (!Load(gl)) return fail("the driver does not share textures between OpenGL and Direct3D, or the game has no OpenGL context here");
  g = new State();
  g->owner = owner;
  g->gl = gl;
  g->first_context = gl.GetCurrentContext();

  // HSF's D3D11 device on the same GPU, by the context's LUID.
  ClearErrors();
  LUID luid{};
  gl.GetUnsignedBytevEXT(DEVICE_LUID, reinterpret_cast<GLubyte*>(&luid));
  if (gl.GetError() != GL_NO_ERROR) return fail("the driver does not say which GPU the game runs on");
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return fail("no DXGI factory");
  if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&g->adapter)))) return fail("the game's GPU was not found among the DXGI adapters");
  ComPtr<ID3D11Device> device11;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
  if (FAILED(D3D11CreateDevice(g->adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1, D3D11_SDK_VERSION, &device11,
                               nullptr, &context)) ||
      FAILED(device11.As(&g->device11)) || FAILED(context.As(&g->context11)))
    return fail("HSF's D3D11 device (11.1 with fences) could not be made");
  if (FAILED(g->device11->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&g->d3d_done)))) return fail("HSF's D3D11 fence could not be made");
  g->same_frame = MakeShared();
  return true;
}

void Stop() {
  if (g == nullptr) return;
  const HGLRC now = g->gl.GetCurrentContext();
  if (now != nullptr && now == g->first_context) {
    for (Set& set : g->sets)
      for (Input* input : {&set.color, &set.motion, &set.depth, &set.hudless}) Release(*input);
    if (g->semaphore != 0) g->gl.DeleteSemaphoresEXT(1, &g->semaphore);
    if (g->context == now) {
      if (g->resolve != 0) g->gl.DeleteTextures(1, &g->resolve);
      const GLuint names[3] = {g->read_frame, g->draw_frame, g->resolve_frame};
      g->gl.DeleteFramebuffers(3, names);
    }
  }
  delete g;
  g = nullptr;
}

ID3D11Device* Device() { return g != nullptr ? g->device11.Get() : nullptr; }
bool Follows(const void* owner) { return g != nullptr && g->owner == owner; }
bool SameFrame() { return g != nullptr && g->same_frame; }
int SwapInterval() { return g != nullptr && g->gl.GetSwapInterval != nullptr ? g->gl.GetSwapInterval() : 0; }

void LoseSignals(int count) {
  if (g != nullptr) g->lose_signals = count;
}

void BridgeHudless(const Source& picture) {
  if (g == nullptr || g->dead || picture.object == 0) return;
  Set& set = g->sets[g->next_id % SETS];
  if (!FreeOnD3d(set)) return;
  set.hudless_id = 0;
  if (!Fit(set.hudless, picture.width, picture.height, ToDxgi(picture.format))) return;
  FollowContext();
  CopyPicture(picture, set.hudless);
  set.hudless_id = g->next_id;
}

hsf::vk::Frame Bridge(const Source& picture, const Source& motion, const Source& depth) {
  hsf::vk::Frame out;
  if (g == nullptr || g->dead || picture.object == 0) return out;
  if (g->pending_hand) hsf::gl::Handed(out);  // the last one was never confirmed: let it go anyway
  const uint64_t id = g->next_id;
  Set& set = g->sets[id % SETS];
  if (!FreeOnD3d(set)) {
    ++g->stats.busy;
    Unstick(set);
    return out;
  }
  g->stuck_since = 0;
  if (!Fit(set.color, picture.width, picture.height, ToDxgi(picture.format))) return out;
  FollowContext();
  CopyPicture(picture, set.color);
  set.has_motion = CopyData(motion, set.motion);
  set.has_depth = CopyData(depth, set.depth);
  ++g->next_id;
  ++g->stats.frames;
  set.id = id;
  set.d3d_id = 0;
  if (g->same_frame) {
    SignalShared(set, id);
    if (FAILED(g->context11->Wait(g->shared_fence.Get(), id))) {
      Problem("D3D11 could not wait on the shared fence");
      return out;
    }
  } else if (!WaitCopies()) {
    return out;
  }
  set.d3d_id = g->d3d_next++;
  g->pending_hand = true;
  g->pending_d3d = set.d3d_id;
  out.color = set.color.texture.Get();
  out.motion = set.has_motion ? set.motion.texture.Get() : nullptr;
  out.depth = set.has_depth ? set.depth.texture.Get() : nullptr;
  out.hudless = set.hudless_id == id ? set.hudless.texture.Get() : nullptr;
  out.id = set.d3d_id;
  ++g->stats.handed;
  return out;
}

void Handed(const hsf::vk::Frame&) {
  if (g == nullptr || !g->pending_hand) return;
  g->context11->Signal(g->d3d_done.Get(), g->pending_d3d);
  g->context11->Flush();
  g->pending_hand = false;
}

hsf::vk::Stats TakeStats() {
  hsf::vk::Stats s;
  if (g == nullptr) return s;
  s = g->stats;
  s.problem = g->problem;
  g->stats = hsf::vk::Stats{};
  return s;
}

}  // namespace hsf::gl
