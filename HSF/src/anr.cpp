// See anr.h.
#include "anr.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

#include "anr_files.h"
#include "safe_try.h"

using Microsoft::WRL::ComPtr;

namespace hsf::anr {
namespace {

using Parameter = ngx::Parameter;
constexpr int NGX_SUCCESS = 1;
constexpr int NGX_FAIL = static_cast<int>(0xBAD00000);
constexpr int CRASHED = -100000;
constexpr int FEATURE_FRAME_GENERATION = 11;
constexpr int NGX_VERSION = 0x15;  // the SDK version whose calls these are
// An old feature is let go this long after its last frame: the GPU and the lists in flight are done with it by then.
constexpr DWORD RETIRE_MS = 1000;
constexpr int GIVE_UP_AFTER = 3;  // refused frames in a row

LogFunction g_log = nullptr;
std::atomic<int> g_lines{0};
void Line(const char* format, ...) {
  if (g_log == nullptr || g_lines.fetch_add(1) >= 48) return;
  char text[512] = "ANR: ";
  va_list args;
  va_start(args, format);
  vsnprintf(text + 5, sizeof(text) - 5, format, args);
  va_end(args);
  g_log(text);
}

// The parameter block for setting ANR up, of HSF's own: the game's belongs to the thread that presents.
class Block final : public Parameter {
 public:
  void Set(const char* name, unsigned long long value) override { values_[name] = static_cast<double>(value); }
  void Set(const char* name, float value) override { values_[name] = static_cast<double>(value); }
  void Set(const char* name, double value) override { values_[name] = value; }
  void Set(const char* name, unsigned int value) override { values_[name] = static_cast<double>(value); }
  void Set(const char* name, int value) override { values_[name] = static_cast<double>(value); }
  void Set(const char* name, ID3D11Resource* value) override { values_[name] = static_cast<void*>(value); }
  void Set(const char* name, ID3D12Resource* value) override { values_[name] = static_cast<void*>(value); }
  void Set(const char* name, void* value) override { values_[name] = value; }
  int Get(const char* name, unsigned long long* value) const override { return Number(name, value); }
  int Get(const char* name, float* value) const override { return Number(name, value); }
  int Get(const char* name, double* value) const override { return Number(name, value); }
  int Get(const char* name, unsigned int* value) const override { return Number(name, value); }
  int Get(const char* name, int* value) const override { return Number(name, value); }
  int Get(const char* name, ID3D11Resource** value) const override { return Pointer(name, value); }
  int Get(const char* name, ID3D12Resource** value) const override { return Pointer(name, value); }
  int Get(const char* name, void** value) const override { return Pointer(name, value); }
  void Reset() override { values_.clear(); }

 private:
  std::map<std::string, std::variant<double, void*>, std::less<>> values_;
  template <typename T>
  int Number(const char* name, T* out) const {
    const auto it = values_.find(name);
    if (it == values_.end() || out == nullptr || !std::holds_alternative<double>(it->second)) return NGX_FAIL;
    *out = static_cast<T>(std::get<double>(it->second));
    return NGX_SUCCESS;
  }
  template <typename T>
  int Pointer(const char* name, T** out) const {
    const auto it = values_.find(name);
    if (it == values_.end() || out == nullptr || !std::holds_alternative<void*>(it->second)) return NGX_FAIL;
    *out = static_cast<T*>(std::get<void*>(it->second));
    return NGX_SUCCESS;
  }
};

using InitFn = int(__cdecl*)(unsigned long long app, const wchar_t* folder, ID3D12Device* device, int version, const void* info);
using PopulateFn = int(__cdecl*)(Parameter* params);
using CreateFn = int(__cdecl*)(ID3D12GraphicsCommandList* list, int feature, Parameter* params, void** handle);
using EvaluateFn = int(__cdecl*)(ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback);
using ReleaseFn = int(__cdecl*)(void* handle);

// ANR's code is not HSF's: a fault inside it ends ANR, not the game.
template <typename Function, typename... Args>
int Guarded(Function function, Args... args) noexcept {
  __try {
    return function(args...);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return CRASHED;
  }
}

// What ANR is set up for.
struct Shape {
  ID3D12Device* device = nullptr;
  uint32_t width = 0, height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  D3D12_COMMAND_LIST_TYPE list = D3D12_COMMAND_LIST_TYPE_DIRECT;  // for the set-up only, not compared
  // DLSS-G moves between a direct and a compute queue while the game runs. ANR follows by itself, and a new set-up would cost seconds of its frames.
  bool Fits(const Shape& other) const { return device == other.device && width == other.width && height == other.height && format == other.format; }
};

struct Dll {
  HMODULE module = nullptr;
  ID3D12Device* device = nullptr;  // the one it was started on, kept
  PopulateFn populate = nullptr;
  CreateFn create = nullptr;
  EvaluateFn evaluate = nullptr;
  ReleaseFn release = nullptr;
};

enum class Stage { idle, starting, ready, failed };
// Never destroyed: ANR has its own threads and hooks on the game's queue until the process ends.
struct State {
  std::mutex lock;  // everything below
  std::wstring folder;
  std::wstring file;
  std::string failure;
  Dll dll;            // written by the background thread only, while `stage` is starting
  Shape shape;
  void* feature = nullptr;
  uint32_t max_frames = 5;
  int refused = 0;
};
State& Get() {
  static auto* const state = new State;
  return *state;
}
std::atomic<Stage> g_stage{Stage::idle};

void Fail(const std::string& why) {
  {
    std::lock_guard guard(Get().lock);
    Get().failure = why;
  }
  g_stage = Stage::failed;
  Line("failed: %s. DLSS-G makes the frames", why.c_str());
}

std::string Hex(int result) {
  if (result == CRASHED) return "it crashed";
  char text[16];
  std::snprintf(text, sizeof(text), "0x%08X", static_cast<unsigned>(result));
  return text;
}

// Empty when ANR's DLL is loaded and started on the device.
std::string Load(const std::wstring& file, ID3D12Device* device, Dll& dll, uint32_t& max_frames) {
  if (dll.module == nullptr) {
    // Its full path: a game has NVIDIA's file of the same name loaded.
    const HMODULE module = LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module == nullptr) return "its nvngx_dlssg.dll does not load (Windows error " + std::to_string(GetLastError()) + ")";
    Dll found;
    found.module = module;
    found.populate = reinterpret_cast<PopulateFn>(GetProcAddress(module, "NVSDK_NGX_D3D12_PopulateParameters_Impl"));
    found.create = reinterpret_cast<CreateFn>(GetProcAddress(module, "NVSDK_NGX_D3D12_CreateFeature"));
    found.evaluate = reinterpret_cast<EvaluateFn>(GetProcAddress(module, "NVSDK_NGX_D3D12_EvaluateFeature"));
    found.release = reinterpret_cast<ReleaseFn>(GetProcAddress(module, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (GetProcAddress(module, OWN_EXPORT) == nullptr || !found.populate || !found.create || !found.evaluate || !found.release) {
      FreeLibrary(module);
      return "the nvngx_dlssg.dll in HSF_anr is not ANR's";
    }
    dll = found;
  }
  if (dll.device == device) return {};
  if (dll.device != nullptr) return "the game made a new graphics device. Restart the game for ANR";
  const auto init = reinterpret_cast<InitFn>(GetProcAddress(dll.module, "NVSDK_NGX_D3D12_Init_Ext"));
  const std::wstring folder = file.substr(0, file.find_last_of(L'\\'));
  const int result = init != nullptr ? Guarded(init, 1ull, folder.c_str(), device, NGX_VERSION, static_cast<const void*>(nullptr)) : NGX_FAIL;
  if (result != NGX_SUCCESS) return "it does not start on this card (" + Hex(result) + ")";
  dll.device = device;
  device->AddRef();
  Block block;
  unsigned int most = 0;
  if (Guarded(dll.populate, static_cast<Parameter*>(&block)) == NGX_SUCCESS && block.Get("DLSSG.MultiFrameCountMax", &most) == NGX_SUCCESS && most != 0) max_frames = most;
  return {};
}

ComPtr<ID3D12Resource> Blank(ID3D12Device* device, const Shape& shape, DXGI_FORMAT format, bool output) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = shape.width;
  desc.Height = shape.height;
  desc.DepthOrArraySize = desc.MipLevels = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Flags = output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  ComPtr<ID3D12Resource> made;
  device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&made));
  return made;
}

// Makes the feature on a list and queue of HSF's own, and waits for them. ANR builds the last of its programs at its first two frames, about 80 ms in which the game would
// stand still, so it gets two blank ones here.
std::string Make(const Dll& dll, const Shape& shape, void** feature) {
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  D3D12_COMMAND_QUEUE_DESC desc{};
  desc.Type = shape.list;
  if (FAILED(shape.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) || FAILED(shape.device->CreateCommandAllocator(shape.list, IID_PPV_ARGS(&allocator))) ||
      FAILED(shape.device->CreateCommandList(0, shape.list, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) || FAILED(shape.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    return "no command queue to set it up on";
  Block block;
  Guarded(dll.populate, static_cast<Parameter*>(&block));
  const bool hdr = shape.format != DXGI_FORMAT_R8G8B8A8_UNORM && shape.format != DXGI_FORMAT_B8G8R8A8_UNORM && shape.format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
                   shape.format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  for (const char* const name : {"CreationNodeMask", "VisibilityNodeMask"}) block.Set(name, 1u);
  for (const char* const name : {"Width", "DLSSG.Width"}) block.Set(name, shape.width);
  for (const char* const name : {"Height", "DLSSG.Height"}) block.Set(name, shape.height);
  block.Set("DLSSG.BackbufferFormat", static_cast<unsigned int>(shape.format));
  block.Set("DLSSG.ColorBuffersHDR", hdr ? 1u : 0u);
  void* made = nullptr;
  const int result = Guarded(dll.create, list.Get(), FEATURE_FRAME_GENERATION, static_cast<Parameter*>(&block), &made);
  if (result != NGX_SUCCESS || made == nullptr) return "it cannot make this picture (" + Hex(result) + ")";
  const ComPtr<ID3D12Resource> picture = Blank(shape.device, shape, shape.format, false), depth = Blank(shape.device, shape, DXGI_FORMAT_R32_FLOAT, false),
                               motion = Blank(shape.device, shape, DXGI_FORMAT_R16G16_FLOAT, false), out = Blank(shape.device, shape, shape.format, true);
  const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  bool finished = done != nullptr, valid = true;
  // The set-up itself, then the blank frames, each on a list of its own.
  for (UINT64 step = 0; step < 3 && finished && valid; ++step) {
    if (step != 0) {
      if (!picture || !depth || !motion || !out) break;
      if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) break;
      block.Set("DLSSG.Backbuffer", picture.Get());
      block.Set("DLSSG.Depth", depth.Get());
      block.Set("DLSSG.MVecs", motion.Get());
      block.Set("DLSSG.OutputInterpolated", out.Get());
      for (const char* const name : {"DLSSG.EnableInterp", "DLSSG.MultiFrameCount", "DLSSG.MultiFrameIndex", "DLSSG.CameraMotionIncluded"}) block.Set(name, 1u);
      for (const char* const name : {"DLSSG.MvecScaleX", "DLSSG.MvecScaleY"}) block.Set(name, 1.0f);
      block.Set("DLSSG.Reset", step == 1 ? 1u : 0u);
      if (Guarded(dll.evaluate, list.Get(), static_cast<const void*>(made), static_cast<const Parameter*>(&block), static_cast<void*>(nullptr)) == CRASHED) return "it crashed at a blank frame";
    }
    valid = SUCCEEDED(list->Close());
    if (!valid) break;
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    finished = SUCCEEDED(queue->Signal(fence.Get(), step + 1)) && SUCCEEDED(fence->SetEventOnCompletion(step + 1, done)) && WaitForSingleObject(done, 10000) == WAIT_OBJECT_0;
  }
  if (done != nullptr) CloseHandle(done);
  if (!valid) return "its set-up commands are not valid";
  if (!finished) {
    // The GPU may still be on it: kept, not freed.
    for (const auto& texture : {picture, depth, motion, out})
      if (texture) texture->AddRef();
    queue.Detach();
    allocator.Detach();
    list.Detach();
    fence.Detach();
    return "its set-up did not finish on the GPU";
  }
  *feature = made;
  return {};
}

// The background thread: g_stage is starting, so nothing evaluates.
void SetUp(Shape shape) {
  auto& state = Get();
  Dll dll;
  void* old = nullptr;
  std::wstring file;
  {
    std::lock_guard guard(state.lock);
    dll = state.dll;
    old = std::exchange(state.feature, nullptr);
    file = state.file;
  }
  const ULONGLONG began = GetTickCount64();
  if (old != nullptr) {
    Sleep(RETIRE_MS);
    Guarded(dll.release, old);
  }
  uint32_t max_frames = 5;
  {
    std::lock_guard guard(state.lock);
    max_frames = state.max_frames;
  }
  std::string why = Load(file, shape.device, dll, max_frames);
  void* feature = nullptr;
  if (why.empty()) why = Make(dll, shape, &feature);
  {
    std::lock_guard guard(state.lock);
    state.dll = dll;
    state.max_frames = max_frames;
    state.feature = feature;
    state.shape = shape;
    state.refused = 0;
  }
  if (!why.empty()) {
    Fail(why);
  } else {
    Line("ready for %ux%u, format %d, up to %ux, set up in %llu ms: %ls", shape.width, shape.height, static_cast<int>(shape.format), max_frames + 1, GetTickCount64() - began, file.c_str());
    g_stage = Stage::ready;
  }
  shape.device->Release();
}

ID3D12Resource* Resource(const Parameter* params, const char* name) {
  ID3D12Resource* resource = nullptr;
  return params->Get(name, &resource) == NGX_SUCCESS ? resource : nullptr;
}

}  // namespace

void Configure(const wchar_t* game_folder, LogFunction log) {
  std::lock_guard guard(Get().lock);
  if (g_log == nullptr) g_log = log;
  if (Get().folder.empty() && game_folder != nullptr) Get().folder = game_folder;
}

bool Preflight() {
  auto& state = Get();
  std::lock_guard guard(state.lock);
  if (!state.file.empty()) return true;
  if (state.folder.empty()) return false;
  state.file = Find(state.folder);
  if (!state.file.empty()) state.failure.clear();
  else state.failure = "ANR's files are not in the HSF_anr folder next to HSF.ini";
  return !state.file.empty();
}

void TryAgain() {
  Stage failed = Stage::failed;
  if (!g_stage.compare_exchange_strong(failed, Stage::idle)) return;
  std::lock_guard guard(Get().lock);
  Get().failure.clear();
}

bool Ready(ID3D12GraphicsCommandList* list, const Parameter* params) {
  const Stage stage = g_stage.load(std::memory_order_acquire);
  if (stage == Stage::starting || stage == Stage::failed) return false;
  ID3D12Resource* const output = Resource(params, "DLSSG.OutputInterpolated");
  if (output == nullptr) return false;
  const D3D12_RESOURCE_DESC desc = output->GetDesc();
  ComPtr<ID3D12Device> device;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
  const Shape shape{device.Get(), static_cast<uint32_t>(desc.Width), desc.Height, desc.Format, list->GetType()};
  if (stage == Stage::ready) {
    std::lock_guard guard(Get().lock);
    if (Get().shape.Fits(shape)) return true;
  }
  if (!Preflight()) return false;
  if (!safetry::Allowed("A1_anr")) {
    Fail("it crashed the game before. Turn ANR back on in CRASH PROTECTION, then restart");
    return false;
  }
  safetry::Begin("A1_anr");
  Line("setting up for %ux%u in the background; DLSS-G makes the frames until then", shape.width, shape.height);
  g_stage = Stage::starting;
  device->AddRef();  // SetUp lets it go
  std::thread(SetUp, shape).detach();
  return false;
}

bool Evaluate(ID3D12GraphicsCommandList* list, const Parameter* params, bool restart) {
  auto& state = Get();
  Dll dll;
  void* feature = nullptr;
  {
    std::lock_guard guard(state.lock);
    dll = state.dll;
    feature = state.feature;
  }
  if (g_stage != Stage::ready || feature == nullptr) return false;
  unsigned int before = 0;
  auto* const block = const_cast<Parameter*>(params);
  const bool change = restart && params->Get("DLSSG.Reset", &before) == NGX_SUCCESS && before == 0;
  if (change) block->Set("DLSSG.Reset", 1u);
  const int result = Guarded(dll.evaluate, list, static_cast<const void*>(feature), params, static_cast<void*>(nullptr));
  if (change) block->Set("DLSSG.Reset", before);
  if (result == NGX_SUCCESS) {
    g_made_at.store(GetTickCount64(), std::memory_order_relaxed);
    std::lock_guard guard(state.lock);
    state.refused = 0;
    return true;
  }
  int refused = 0;
  {
    std::lock_guard guard(state.lock);
    refused = ++state.refused;
  }
  Line("refused a frame: %s", Hex(result).c_str());
  if (result == CRASHED || refused >= GIVE_UP_AFTER) Fail(result == CRASHED ? "it crashed while making a frame" : "it refused three frames in a row (" + Hex(result) + ")");
  return false;
}

Status Snapshot() {
  auto& state = Get();
  Status s;
  const Stage stage = g_stage;
  s.starting = stage == Stage::starting;
  s.ready = stage == Stage::ready;
  s.failed = stage == Stage::failed;
  std::lock_guard guard(state.lock);
  s.preflight = !state.file.empty();
  s.max_frames = state.max_frames;
  s.failure = state.failure;
  return s;
}

}  // namespace hsf::anr
