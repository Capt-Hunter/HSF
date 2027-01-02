// See xmx.h. Ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT, Copyright (c) 2026 ImDreamt), commit 8b854ff: the hook from
// xmx_hook.hpp, the generator from xmx_generator.hpp, the decisions from xmx_policy.hpp. HSF's changes: HSF's own hook patcher
// (hook_patch.h) in place of Detours, HSF.log in place of ReShade's log, the Intel files in HSF_streamline (or next to HSF.ini), and background discovery of generator modules. The multi-frame model
// (3x to 6x) is in xmx_model.cpp. Not ported yet: the HUD composition (step 6), the panel and support report.
#include "xmx.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "anr.h"
#include "anr_files.h"
#include "hook_patch.h"
#include "ngx_input.h"
#include "xmx_model.h"
#include "xmx_discovery.h"
#include "xmx_tensor.h"

using Microsoft::WRL::ComPtr;

namespace hsf::xmx {
namespace {

using Parameter = hsf::ngx::Parameter;
constexpr int NGX_SUCCESS = 0x1;
constexpr int NGX_FAIL = static_cast<int>(0xBAD00000);

LogFunction g_log = nullptr;
std::atomic<uint32_t> g_lines{0};
// At most 64 lines a process from XeMFG, as theirs keeps to 48: a fault that repeats every frame must not fill HSF.log.
void Line(const char* format, ...) {
  if (g_log == nullptr || g_lines.fetch_add(1, std::memory_order_relaxed) >= 64) return;
  char text[512] = "XeMFG: ";
  va_list args;
  va_start(args, format);
  vsnprintf(text + 7, sizeof(text) - 7, format, args);
  va_end(args);
  g_log(text);
}

// What happened to the generated frames DLSS-G asked for: made by XeFG, the real frame shown again (no pair, a reset, past the model's
// limit, a failure), or XeFG's Execute refused. One line every 5 s while frames come, outside the 64-line limit: it is the one proof that XeFG
// makes the frames, since a repeated frame looks the same to an fps counter.
std::atomic<uint64_t> g_made{0}, g_repeated{0}, g_refused{0};
// Real frames captured, and how many of them came with a HUD-less image, which XeFG uses to keep the UI still.
std::atomic<uint64_t> g_captured{0}, g_hudless{0};
// XeFG's GPU time (GpuTimer): the sum and how many generated frames it covers, since the last line.
std::atomic<uint64_t> g_gpu_ns{0}, g_gpu_count{0};
uint64_t g_stats_tick = 0;
uint64_t g_stats_made = 0, g_stats_repeated = 0, g_stats_refused = 0, g_stats_captured = 0, g_stats_hudless = 0, g_stats_launches = 0, g_stats_fallbacks = 0;
// This process's video memory and what Windows gives it, in bytes. Past the budget Windows moves memory out of the card, and the game crawls.
IDXGIAdapter3* g_adapter = nullptr;  // the card XeFG runs on; kept, as the process ends with it
LUID g_adapter_luid{};
std::mutex g_adapter_lock;
void FollowAdapter(ID3D12Device* device) {
  const LUID luid = device->GetAdapterLuid();
  std::lock_guard guard(g_adapter_lock);
  if (g_adapter != nullptr && std::memcmp(&luid, &g_adapter_luid, sizeof(luid)) == 0) return;
  using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
  const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
  const auto create = dxgi != nullptr ? reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter3> adapter;
  if (create == nullptr || FAILED(create(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) return;
  if (g_adapter != nullptr) g_adapter->Release();
  g_adapter = adapter.Detach();
  g_adapter_luid = luid;
}
bool VideoMemory(uint64_t& used, uint64_t& budget) {
  std::lock_guard guard(g_adapter_lock);
  DXGI_QUERY_VIDEO_MEMORY_INFO info{};
  if (g_adapter == nullptr || FAILED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0) return false;
  used = info.CurrentUsage;
  budget = info.Budget;
  return true;
}

// ANR's line, every 5 s while it makes the frames. Its GPU time is not in it: ANR works on a device of its own.
void AnrStats() {
  const uint64_t now = GetTickCount64();
  if (g_stats_tick == 0) g_stats_tick = now;
  if (now - g_stats_tick < 5000 || g_log == nullptr) return;
  g_stats_tick = now;
  const uint64_t made = g_made.load(std::memory_order_relaxed), repeated = g_repeated.load(std::memory_order_relaxed), captured = g_captured.load(std::memory_order_relaxed),
                 hudless = g_hudless.load(std::memory_order_relaxed);
  char text[240];
  snprintf(text, sizeof(text), "ANR: last 5 s: %llu generated, %llu real frames shown again, HUD-less image on %llu of %llu real frames",
           static_cast<unsigned long long>(made - g_stats_made), static_cast<unsigned long long>(repeated - g_stats_repeated),
           static_cast<unsigned long long>(hudless - g_stats_hudless), static_cast<unsigned long long>(captured - g_stats_captured));
  g_stats_made = made;
  g_stats_repeated = repeated;
  g_stats_captured = captured;
  g_stats_hudless = hudless;
  g_log(text);
}

void Stats() {
  // NGX may evaluate from more than one thread; whoever holds this writes the line.
  static std::mutex lock;
  std::unique_lock<std::mutex> guard(lock, std::try_to_lock);
  if (!guard.owns_lock()) return;
  const uint64_t now = GetTickCount64();
  if (g_stats_tick == 0) g_stats_tick = now;
  if (now - g_stats_tick < 5000 || g_log == nullptr) return;
  g_stats_tick = now;
  const uint64_t made = g_made.load(std::memory_order_relaxed), repeated = g_repeated.load(std::memory_order_relaxed),
                 refused = g_refused.load(std::memory_order_relaxed), captured = g_captured.load(std::memory_order_relaxed),
                 hudless = g_hudless.load(std::memory_order_relaxed);
  char text[500];
  const uint64_t timed = g_gpu_count.exchange(0, std::memory_order_relaxed), gpu_ns = g_gpu_ns.exchange(0, std::memory_order_relaxed);
  snprintf(text, sizeof(text), "XeMFG: last 5 s: %llu generated by XeFG at %.2f ms GPU each, %llu real frames shown again, %llu refused by XeFG, HUD-less image on %llu of %llu real frames",
           static_cast<unsigned long long>(made - g_stats_made), timed != 0 ? static_cast<double>(gpu_ns) / static_cast<double>(timed) / 1e6 : 0.0, static_cast<unsigned long long>(repeated - g_stats_repeated),
           static_cast<unsigned long long>(refused - g_stats_refused), static_cast<unsigned long long>(hudless - g_stats_hudless),
           static_cast<unsigned long long>(captured - g_stats_captured));
  // How many of XeFG's network programs ran on the tensor cores, of those that can. Nothing is added when they are not used.
  const tensor::Status cores = tensor::Snapshot();
  const uint64_t launches = cores.launches - g_stats_launches, shaders = cores.fallbacks - g_stats_fallbacks;
  if (const size_t length = strlen(text); launches != 0)
    snprintf(text + length, sizeof(text) - length, ", tensor cores ran %llu of %llu network steps", static_cast<unsigned long long>(launches), static_cast<unsigned long long>(launches + shaders));
  if (uint64_t used = 0, budget = 0; VideoMemory(used, budget)) {
    const size_t length = strlen(text);
    snprintf(text + length, sizeof(text) - length, "; this process uses %.1f of the %.1f GB of video memory Windows gives it%s", static_cast<double>(used) / 1073741824.0,
             static_cast<double>(budget) / 1073741824.0, used > budget ? ": OVER, the game will slow down" : used > budget / 100 * 95 ? ": nearly full" : "");
  }
  g_stats_launches = cores.launches;
  g_stats_fallbacks = cores.fallbacks;
  g_stats_captured = captured;
  g_stats_hudless = hudless;
  g_stats_made = made;
  g_stats_repeated = repeated;
  g_stats_refused = refused;
  g_log(text);
}

// ---- Decisions (xmx_policy.hpp) ----
namespace policy {
// EvaluateFeature has no queue to wait on, so age stands in for a fence: far more real frames than any game keeps in flight.
constexpr uint64_t kRetireAfterPairs = 16;
// XeFG's contexts are not destroyed (the function's contract is unverified), so a game that keeps resizing stops generating instead of
// filling the VRAM.
constexpr uint32_t kMaxContexts = 16;
// A longer gap between real frames is a pause, not a pair to interpolate.
constexpr uint64_t kStalePairMs = 500;

// Keeps resources alive until the commands that used them have finished.
template <class T>
class RetireQueue {
  struct Entry {
    T item;
    uint64_t due;
  };
  std::vector<Entry> entries;

 public:
  void Push(T item, uint64_t pair) { entries.push_back({std::move(item), pair + kRetireAfterPairs}); }
  void Collect(uint64_t pair) {
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry& entry) { return entry.due <= pair; }), entries.end());
  }
};

struct ContextShape {
  const void* device;
  uint32_t width, height, format, flags;
  friend constexpr bool operator==(const ContextShape&, const ContextShape&) = default;
};

constexpr bool PairIsStale(uint64_t lastCaptureMs, uint64_t nowMs) { return lastCaptureMs != 0 && nowMs - lastCaptureMs > kStalePairMs; }

// DLSS-G's frames of one pair mapped onto what the model can produce. Frames past the model's limit show the last one generated.
struct FramePlan {
  uint32_t count, index;
  bool repeat, limited;
};
constexpr FramePlan PlanFrames(uint32_t requested, uint32_t index, uint32_t maxFrames) {
  const uint32_t wanted = requested ? requested : 1;
  const uint32_t count = wanted < maxFrames ? wanted : maxFrames;
  const uint32_t position = index < 1 ? 1 : index > wanted ? wanted : index;
  return {count, position < count ? position : count, position > count, wanted > count};
}

// CopyResource needs the same dimensions and the same typeless family.
constexpr int CopyFamily(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
      return 1;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return 2;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      return 3;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
      return 4;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
      return 5;
    default:
      return 0;
  }
}
constexpr bool CanCopy(uint64_t targetWidth, uint32_t targetHeight, DXGI_FORMAT target, uint64_t sourceWidth, uint32_t sourceHeight, DXGI_FORMAT source) {
  if (targetWidth != sourceWidth || targetHeight != sourceHeight) return false;
  return target == source || (CopyFamily(target) != 0 && CopyFamily(target) == CopyFamily(source));
}

// The part of a texture a game declares valid; a declaration that is absent or falls outside the texture means all of it.
struct Area {
  uint32_t x, y, width, height;
};
constexpr Area InputArea(uint32_t textureWidth, uint32_t textureHeight, Area declared) {
  const bool fits = declared.width != 0 && declared.height != 0 && uint64_t{declared.x} + declared.width <= textureWidth &&
                    uint64_t{declared.y} + declared.height <= textureHeight;
  return fits ? declared : Area{0, 0, textureWidth, textureHeight};
}
// XeFG answers -4 when depth and motion differ in size (Phantom Blade Zero: 1488x836 and 1485x836), so both describe the area they share.
constexpr std::pair<Area, Area> SharedArea(Area depth, Area motion) {
  const uint32_t width = depth.width < motion.width ? depth.width : motion.width;
  const uint32_t height = depth.height < motion.height ? depth.height : motion.height;
  return {Area{depth.x, depth.y, width, height}, Area{motion.x, motion.y, width, height}};
}

// Why the last evaluation produced no generated frame.
enum class Idle : int { None, MissingInputs, NoPair, GameReset, HudlessChanged, ExecuteError, NoOutput, CopyMismatch, Count };
constexpr const char* IdleText(Idle idle) {
  switch (idle) {
    case Idle::MissingInputs: return "the game sent no color, depth or motion input";
    case Idle::NoPair: return "waiting for two real frames in a row";
    case Idle::GameReset: return "the game reset its history";
    case Idle::HudlessChanged: return "the game's HUD-less input came and went";
    case Idle::ExecuteError: return "XeFG returned an error";
    case Idle::NoOutput: return "XeFG produced no frame";
    case Idle::CopyMismatch: return "the game's textures do not match in size or format";
    default: return "";
  }
}
}  // namespace policy

// ---- The generator (xmx_generator.hpp) ----
// Offsets are for libxess_fg.dll 1.3.1.78 (their docs/research/xemfg-modo-xmx-2026-11-01.md); any other build is refused.
constexpr DWORD kKnownTimestamp = 0x69CB0F4D;
constexpr uintptr_t kFactoryRva = 0x1853B0;
constexpr uintptr_t kContextVtableRva = 0xF45D48;
constexpr uintptr_t kInitRva = 0x1871C0;
constexpr uintptr_t kExecuteRva = 0x185800;
constexpr auto kBackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto kInputState = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto kOutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto kXefgInputState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

#pragma pack(push, 8)
struct InitParams {
  uint32_t width, height, format, flags, maxFrames, creationMask, visibleMask, reserved;
  void* tempBufferHeap;
  uint64_t bufferOffset;
  void* tempTextureHeap;
  uint64_t textureOffset;
  void* pipelineLibrary;
  uint32_t uiMode, reserved2;
};
struct Input {
  ID3D12Resource* resource;
  uint32_t baseX, baseY, width, height;
};
struct FrameData {
  Input backbuffer, depth, motion, ui, hudless;
  float view[16], projection[16], resolution[2], jitter[2], motionScale[2];
  uint32_t reset;
  float renderTimeMs;
};
struct ExecuteParams {
  FrameData previous, next;
  ID3D12Resource* const* outputs;
  const uint32_t* outputBases;
  uint8_t outputCount;
  uint8_t reserved[3];
  uint32_t networkScales;  // 0: the default
  void* descriptorHeap;    // null: XeFG's own
  uint32_t heapOffset, uiComposition;
  // The per-pair work runs in the call starting at 0; later calls reuse it.
  uint32_t firstFrame, frameCount;
};
#pragma pack(pop)
static_assert(sizeof(InitParams) == 80 && sizeof(Input) == 24 && sizeof(FrameData) == 0x118);
static_assert(offsetof(FrameData, view) == 0x78 && offsetof(FrameData, reset) == 0x110);
static_assert(offsetof(ExecuteParams, next) == 0x118 && offsetof(ExecuteParams, outputs) == 0x230);
static_assert(offsetof(ExecuteParams, outputCount) == 0x240 && offsetof(ExecuteParams, descriptorHeap) == 0x248);
static_assert(offsetof(ExecuteParams, firstFrame) == 0x258 && sizeof(ExecuteParams) == 0x260);
constexpr uint32_t kMaxFrames = 5;

struct Copies {
  ComPtr<ID3D12Resource> backbuffer, depth, motion, hudless;
  FrameData data{};
  bool valid{};
};
// XeFG's own GPU time for each generated frame, for the log. A slot is read back when its turn comes again, 64 generated frames later, and never
// waited for. A failure to make it only leaves the time out of the log.
class GpuTimer {
 public:
  void Begin(ID3D12Device* device, ID3D12GraphicsCommandList* list) {
    if (device != device_ || list->GetType() != type_) Make(device, list->GetType());
    if (times_ == nullptr) return;
    if (used_ >= kSlots) {
      const uint64_t begin = times_[slot_ * 2], end = times_[slot_ * 2 + 1];
      if (end > begin) {
        const uint64_t ns = static_cast<uint64_t>(static_cast<double>(end - begin) * 1e9 / static_cast<double>(frequency_));
        g_gpu_ns.fetch_add(ns, std::memory_order_relaxed);
        g_gpu_count.fetch_add(1, std::memory_order_relaxed);
        tensor::NoteTime(tags_[slot_], ns);
      }
    }
    list->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * 2);
  }
  void End(ID3D12GraphicsCommandList* list, uint32_t tag) {
    if (times_ == nullptr) return;
    tags_[slot_] = tag;
    list->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * 2 + 1);
    list->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * 2, 2, readback_.Get(), slot_ * 16);
    slot_ = (slot_ + 1) % kSlots;
    ++used_;
  }

 private:
  static constexpr uint32_t kSlots = 64;
  void Make(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) {
    // The old ones may still be in use by the GPU: kept, not freed. A game changes its device a few times at most.
    if (queries_ != nullptr) queries_.Detach();
    if (readback_ != nullptr) readback_.Detach();
    device_ = device;
    type_ = type;
    times_ = nullptr;
    slot_ = 0;
    used_ = 0;
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = type;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) || FAILED(queue->GetTimestampFrequency(&frequency_)) || frequency_ == 0) return;
    const D3D12_QUERY_HEAP_DESC heap{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 2, 0};
    const D3D12_HEAP_PROPERTIES properties{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kSlots * 16;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    if (FAILED(device->CreateQueryHeap(&heap, IID_PPV_ARGS(&queries_))) ||
        FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback_))) ||
        FAILED(readback_->Map(0, nullptr, &mapped)))
      return;
    times_ = static_cast<const volatile uint64_t*>(mapped);
  }
  ID3D12Device* device_ = nullptr;
  D3D12_COMMAND_LIST_TYPE type_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12QueryHeap> queries_;
  ComPtr<ID3D12Resource> readback_;
  const volatile uint64_t* times_ = nullptr;  // two per slot, mapped for good
  uint64_t frequency_ = 0, used_ = 0;
  uint32_t slot_ = 0;
  uint32_t tags_[kSlots]{};  // tensor::ExecuteScope::TimeTag of the frame in each slot
};

struct State {
  ComPtr<ID3D12Device> device;
  void* context{};  // the C functions' handle: { 'DX12', XefgContext* }
  HMODULE fg{};
  uint32_t width{}, height{}, flags{};
  DXGI_FORMAT format{};
  std::array<Copies, 2> frames;
  uint32_t current{};
  std::array<ComPtr<ID3D12Resource>, kMaxFrames> outputs;
  GpuTimer timer;
  // Resources replaced while earlier commands may still be using them.
  policy::RetireQueue<ComPtr<ID3D12Resource>> retired;
  uint64_t pairs{};
  uint64_t lastCaptureMs{};
  bool lastGenerated{};
  uint32_t contexts{};
  uint32_t maxFrames{1};
  D3D12_RESOURCE_DESC outputDesc{};
  bool published{};
  bool failed{};
  // The last shape XeFG's Init refused, retried only once the shape changes.
  bool refused{};
  policy::ContextShape refusedShape{};
  // Contexts set aside when the shape changed, taken back when it changes back. PBZ flips its motion source between the game's DLSS data
  // and HSF's flow, the depth convention (an Init flag) flips with it, and a new Init on every flip stalled the game.
  struct Parked {
    policy::ContextShape shape;
    void* context;
    uint32_t maxFrames;
  };
  std::vector<Parked> parked;
};
// Never destroyed: XeFG's contexts and the hooks outlive any clean-up order at exit.
State& Get() {
  static auto* state = new State;
  return *state;
}

std::atomic<int> g_engine{ENGINE_DLSSG};
bool Wanted(int engine) { return g_engine.load(std::memory_order_acquire) == engine; }
bool g_configured = false;
wchar_t g_folder[MAX_PATH] = L"";
// Where the Intel files are: HSF_streamline when libxess_fg.dll is there, else the game's folder (g_folder). In HSF_streamline they never clash
// with a game's own XeSS frame generation files, which have the same names.
wchar_t g_intel_folder[MAX_PATH] = L"";
std::atomic<uint64_t> g_last_generated_tick{0};
std::atomic<uint64_t> g_last_evaluate_tick{0};
std::atomic<int> g_evaluations_logged{0};
std::atomic<int> g_hooks_installed{0}, g_hooks_failed{0};
std::atomic<uint32_t> g_frames_limit{0};
std::atomic<uint32_t> g_max_frames{1};
std::atomic<uint32_t> g_idle_logged{0};
std::mutex g_failure_lock;
std::string g_failure;
std::string g_model_note;  // under g_failure_lock: Status::model
std::atomic<bool> g_published{false};
std::atomic<bool> g_preflight_passed{false};

void Fail(const std::string& reason) {
  {
    std::lock_guard guard(g_failure_lock);
    g_failure = reason;
  }
  Line("failed: %s", reason.c_str());
}
void ClearFailure() {
  std::lock_guard guard(g_failure_lock);
  g_failure.clear();
}
// One log line per reason, however often the state flips.
void NoteIdle(policy::Idle idle) {
  if (idle == policy::Idle::None) return;
  const uint32_t bit = 1u << static_cast<int>(idle);
  if ((g_idle_logged.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) Line("not generating: %s", policy::IdleText(idle));
}

std::wstring IntelPath(const wchar_t* file) { return std::wstring(g_intel_folder) + L"\\" + file; }

DWORD FileTimestamp(const std::wstring& path) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return 0;
  IMAGE_DOS_HEADER dos{};
  IMAGE_NT_HEADERS nt{};
  DWORD read = 0;
  DWORD stamp = 0;
  if (ReadFile(file, &dos, sizeof(dos), &read, nullptr) && read == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
      SetFilePointer(file, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER && ReadFile(file, &nt, sizeof(nt), &read, nullptr) &&
      read == sizeof(nt) && nt.Signature == IMAGE_NT_SIGNATURE)
    stamp = nt.FileHeader.TimeDateStamp;
  CloseHandle(file);
  return stamp;
}
bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// Before any hook: hooking stops NVIDIA's generation, so a mode that cannot run must leave it alone. Reads the files without loading them.
// Looked at again at each pick of XeMFG until it passes: the player may have put the files there meanwhile.
bool Preflight() {
  if (g_preflight_passed) return true;
  const bool passed = [] {
    if (!Exists(IntelPath(L"libxess_fg.dll"))) {
      Fail("libxess_fg.dll not found in HSF_streamline or next to HSF.ini");
      return false;
    }
    if (FileTimestamp(IntelPath(L"libxess_fg.dll")) != kKnownTimestamp) {
      Fail("libxess_fg.dll is not the supported 1.3.1.78");
      return false;
    }
    if (!Exists(IntelPath(L"libxell.dll"))) {
      Fail("libxell.dll not found next to libxess_fg.dll");
      return false;
    }
    Line("preflight passed: libxess_fg.dll 1.3.1.78 and libxell.dll in %ls", g_intel_folder);
    return true;
  }();
  g_preflight_passed = passed;
  return passed;
}

// XeFG's own functions, called by address: a fault inside them is caught, and the engine stops instead of the game.
int Guarded(void* function, void* context, void* a, void* b) noexcept {
  using Call = int(__cdecl*)(void*, void*, void*);
  __try {
    return reinterpret_cast<Call>(function)(context, a, b);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return -100000;
  }
}

std::string ModulePath(HMODULE module) {
  char text[MAX_PATH] = "";
  return module != nullptr && GetModuleFileNameA(module, text, MAX_PATH) ? std::string(text) : std::string("not loaded");
}

// XeMFG's own two Intel files, loaded by full path, and the activation context that makes their names mean these copies. A game that ships
// its own XeSS frame generation (Assassin's Creed Shadows: 1.2) loads files with the same names, often before HSF is in. libxess_fg.dll
// never imports libxell.dll: it asks for the module already loaded under that name, and with two loaded Windows may hand it the game's. An
// activation context listing both names, with HSF's folder as its directory, is looked at before the loaded modules, so while it is active
// on a thread the names resolve to XeMFG's copies. It is active around every call into XeFG (IntelScope). Next to HSF.ini (the game's
// folder) the files are the game's own anyway, so no context is made there.
HMODULE g_own_fg = nullptr;
HMODULE g_own_ll = nullptr;
HANDLE g_actctx = INVALID_HANDLE_VALUE;

struct IntelScope {
  ULONG_PTR cookie{};
  bool on{};
  IntelScope() { on = g_actctx != INVALID_HANDLE_VALUE && ActivateActCtx(g_actctx, &cookie) != FALSE; }
  ~IntelScope() {
    if (on) DeactivateActCtx(0, cookie);
  }
  IntelScope(const IntelScope&) = delete;
  IntelScope& operator=(const IntelScope&) = delete;
};

// The manifest is written next to the Intel files (Windows takes the files from the manifest's own folder; a manifest in TEMP with
// lpAssemblyDirectory set finds nothing), under a name of this process's own, read once by CreateActCtxW and deleted.
HANDLE MakeIntelContext() {
  static const char kManifest[] =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
      "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\r\n"
      "  <assemblyIdentity type=\"win32\" name=\"HSF.XeMFG.Intel\" version=\"1.0.0.0\" processorArchitecture=\"amd64\"/>\r\n"
      "  <file name=\"libxess_fg.dll\"/>\r\n"
      "  <file name=\"libxell.dll\"/>\r\n"
      "</assembly>\r\n";
  const std::wstring path = IntelPath((L"hsf_xemfg_" + std::to_wstring(GetCurrentProcessId()) + L".manifest").c_str());
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
  if (file == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
  DWORD written = 0;
  const BOOL ok = WriteFile(file, kManifest, static_cast<DWORD>(sizeof(kManifest) - 1), &written, nullptr);
  CloseHandle(file);
  HANDLE context = INVALID_HANDLE_VALUE;
  if (ok) {
    ACTCTXW desc{};
    desc.cbSize = sizeof(desc);
    desc.lpSource = path.c_str();
    context = CreateActCtxW(&desc);
  }
  DeleteFileW(path.c_str());
  return context;
}

// Loads XeMFG's two files and checks that XeFG will find them by name. Empty when all is well, else why not (then no hook goes in: plain DLSS-G).
std::string LoadOwnIntel() {
  static const std::string why = []() -> std::string {
    if (_wcsicmp(g_intel_folder, g_folder) != 0) {
      g_actctx = MakeIntelContext();
      if (g_actctx == INVALID_HANDLE_VALUE) return "no activation context for HSF_streamline (the folder may not be writable)";
    }
    IntelScope scope;
    // libxell first: libxess_fg looks for it already loaded.
    g_own_ll = LoadLibraryExW(IntelPath(L"libxell.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    g_own_fg = LoadLibraryExW(IntelPath(L"libxess_fg.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (g_own_ll == nullptr) return "libxell.dll could not be loaded";
    if (g_own_fg == nullptr) return "libxess_fg.dll could not be loaded";
    const auto* base = reinterpret_cast<const unsigned char*>(g_own_fg);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kKnownTimestamp) return "the libxess_fg.dll in use (" + ModulePath(g_own_fg) + ") is not 1.3.1.78";
    // What XeFG will get when it asks for libxell.dll by name.
    const HMODULE by_name = GetModuleHandleW(L"libxell.dll");
    if (by_name != g_own_ll) return "libxell.dll by name gives " + ModulePath(by_name) + ", not XeMFG's " + ModulePath(g_own_ll);
    Line("Intel files loaded: %s and %s%s", ModulePath(g_own_fg).c_str(), ModulePath(g_own_ll).c_str(),
         scope.on ? " (activation context: their names mean these copies, even with a game's own loaded)" : "");
    return {};
  }();
  return why;
}

bool LoadContext(ID3D12Device* device) {
  auto& state = Get();
  if (const std::string why = LoadOwnIntel(); !why.empty()) {
    Fail(why);
    return false;
  }
  state.fg = g_own_fg;
  auto* base = reinterpret_cast<unsigned char*>(state.fg);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  // A copy the game loaded itself wins over HSF's folder, and may be another build.
  if (nt->FileHeader.TimeDateStamp != kKnownTimestamp) {
    Fail("the libxess_fg.dll in use (" + ModulePath(state.fg) + ") is not 1.3.1.78");
    return false;
  }
  if (!state.published) {
    state.published = true;
    const HMODULE ll = g_own_ll;
    Line("runtime %s and %s", ModulePath(state.fg).c_str(), ModulePath(ll).c_str());
    // Before XeFG's first context: its pipelines and frame limits are fixed when a context is made.
    const auto model = model::Publish(state.fg, ll, g_folder);
    state.maxFrames = model.max_frames;
    g_max_frames.store(model.max_frames, std::memory_order_relaxed);
    if (model.max_frames > 1) Line("3x to %ux ready (multi-frame model, programs from %s)", model.max_frames + 1, model.source.c_str());
    else Line("Intel's own 2x model only: %s", model.why.c_str());
    {
      std::lock_guard guard(g_failure_lock);
      g_model_note = model.max_frames > 1 ? model.source : model.why;
    }
    g_published = true;
  }
  void** wrapper = nullptr;
  const auto created = Guarded(base + kFactoryRva, device, &wrapper, nullptr);
  if (created != 0 || wrapper == nullptr) {
    Fail("XeFG's factory returned " + std::to_string(created));
    return false;
  }
  // { 'DX12' magic, XefgContext* }
  if (wrapper[1] == nullptr || reinterpret_cast<uintptr_t>(*static_cast<void***>(wrapper[1])) - reinterpret_cast<uintptr_t>(base) != kContextVtableRva) {
    Fail("unexpected XeFG context layout");
    return false;
  }
  state.context = wrapper;
  return true;
}

ComPtr<ID3D12Resource> Texture(ID3D12Device* device, D3D12_RESOURCE_DESC desc, D3D12_RESOURCE_STATES initial, D3D12_RESOURCE_FLAGS flags) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  desc.Flags = flags;
  desc.MipLevels = 1;
  desc.DepthOrArraySize = 1;
  desc.SampleDesc = {1, 0};
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Alignment = 0;
  ComPtr<ID3D12Resource> resource;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr, IID_PPV_ARGS(&resource)))) return nullptr;
  return resource;
}
void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  if (from == to) return;
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  barrier.Transition.StateBefore = from;
  barrier.Transition.StateAfter = to;
  list->ResourceBarrier(1, &barrier);
}
// Copies between resources left in their original states. A mismatch would be undefined on the GPU: the target keeps what it had.
void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* target, D3D12_RESOURCE_STATES targetState, ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState) {
  const auto to = target->GetDesc(), from = source->GetDesc();
  if (!policy::CanCopy(to.Width, to.Height, to.Format, from.Width, from.Height, from.Format)) {
    NoteIdle(policy::Idle::CopyMismatch);
    return;
  }
  Barrier(list, target, targetState, D3D12_RESOURCE_STATE_COPY_DEST);
  Barrier(list, source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(target, source);
  Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
  Barrier(list, target, D3D12_RESOURCE_STATE_COPY_DEST, targetState);
}
ID3D12Resource* Resource(const Parameter* params, const char* name) {
  ID3D12Resource* value = nullptr;
  return params->Get(name, &value) == NGX_SUCCESS ? value : nullptr;
}
template <class T>
T Value(const Parameter* params, const char* name, T fallback) {
  T value{};
  return params->Get(name, &value) == NGX_SUCCESS ? value : fallback;
}
// Each copy has a shape to follow. The old one may be in a command list still on the GPU (dynamic resolution, a DLSS mode change), so
// it is retired, not released.
bool Capture(ID3D12Device* device, ID3D12GraphicsCommandList* list, ComPtr<ID3D12Resource>& copy, ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState) {
  auto& state = Get();
  if (source == nullptr) {
    if (copy) state.retired.Push(std::move(copy), state.pairs);
    copy.Reset();
    return true;
  }
  const auto desc = source->GetDesc();
  if (!copy || copy->GetDesc().Width != desc.Width || copy->GetDesc().Height != desc.Height || copy->GetDesc().Format != desc.Format) {
    if (copy) state.retired.Push(std::move(copy), state.pairs);
    copy = Texture(device, desc, kXefgInputState, D3D12_RESOURCE_FLAG_NONE);
    if (!copy) return false;
  }
  // The tagged resource arrives in its tagged state, which a direct list can leave and restore. Streamline 2.14 evaluates on a compute
  // list, where graphics states (render target, depth) cannot be named, and hands NGX its inputs as non-pixel shader resources.
  auto from = static_cast<D3D12_RESOURCE_STATES>(tagstates::StateOf(source, sourceState));
  constexpr auto kGraphicsOnly =
      D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  if (list->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE && (from & kGraphicsOnly) != 0) from = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  Copy(list, copy.Get(), kXefgInputState, source, from);
  return true;
}
Input Describe(ID3D12Resource* copy) {
  Input input{};
  input.resource = copy;
  if (copy != nullptr) {
    const auto desc = copy->GetDesc();
    input.width = static_cast<uint32_t>(desc.Width);
    input.height = desc.Height;
  }
  return input;
}
policy::Area DeclaredArea(const Parameter* params, const std::string& name, const Input& input) {
  return policy::InputArea(input.width, input.height,
                           {Value<unsigned int>(params, (name + "SubrectBaseX").c_str(), 0u), Value<unsigned int>(params, (name + "SubrectBaseY").c_str(), 0u),
                            Value<unsigned int>(params, (name + "SubrectWidth").c_str(), 0u), Value<unsigned int>(params, (name + "SubrectHeight").c_str(), 0u)});
}
void Assign(Input& input, const policy::Area& area) {
  input.baseX = area.x;
  input.baseY = area.y;
  input.width = area.width;
  input.height = area.height;
}
// XeFG compares these fields, not the textures, so the copies can keep their shape.
void MatchDepthAndMotion(const Parameter* params, FrameData& data) {
  if (data.depth.width == data.motion.width && data.depth.height == data.motion.height) return;
  const auto [depth, motion] = policy::SharedArea(DeclaredArea(params, "DLSSG.Depth", data.depth), DeclaredArea(params, "DLSSG.MVecs", data.motion));
  static std::atomic_bool logged{false};
  if (!logged.exchange(true))
    Line("depth %ux%u and motion %ux%u differ, using %ux%u at depth %u,%u motion %u,%u", data.depth.width, data.depth.height, data.motion.width, data.motion.height,
         depth.width, depth.height, depth.x, depth.y, motion.x, motion.y);
  Assign(data.depth, depth);
  Assign(data.motion, motion);
}
constexpr uint32_t kFlagDepthInverted = 1u << 0;
constexpr uint32_t kFlagMotionJittered = 1u << 4;

bool Prepare(ID3D12GraphicsCommandList* list, const Parameter* params, const D3D12_RESOURCE_DESC& output) {
  auto& state = Get();
  uint32_t flags = 0;
  if (Value<int>(params, "DLSSG.DepthInverted", 0) != 0) flags |= kFlagDepthInverted;
  if (Value<int>(params, "DLSSG.MvecJittered", 0) != 0) flags |= kFlagMotionJittered;
  const auto width = static_cast<uint32_t>(output.Width);
  ComPtr<ID3D12Device> device;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
  const policy::ContextShape wanted{device.Get(), width, output.Height, static_cast<uint32_t>(output.Format), flags};
  if (state.context != nullptr && wanted == policy::ContextShape{state.device.Get(), state.width, state.height, static_cast<uint32_t>(state.format), state.flags}) return true;
  // A shape XeFG refused is not retried every frame, but another shape (a resolution or HDR change) is.
  if (state.refused && wanted == state.refusedShape) return false;
  if (state.context != nullptr) {
    const auto retire = [&](ComPtr<ID3D12Resource>& resource) {
      if (resource) state.retired.Push(std::move(resource), state.pairs);
      resource.Reset();
    };
    for (auto& frame : state.frames) {
      retire(frame.backbuffer);
      retire(frame.depth);
      retire(frame.motion);
      retire(frame.hudless);
      frame = {};
    }
    for (auto& texture : state.outputs) retire(texture);
    // Its commands may be in flight, so it stays alive; kept for a return to this shape.
    state.parked.push_back({policy::ContextShape{state.device.Get(), state.width, state.height, static_cast<uint32_t>(state.format), state.flags},
                            state.context, state.maxFrames});
    state.context = nullptr;
    state.lastGenerated = false;
  }
  for (auto it = state.parked.begin(); it != state.parked.end(); ++it) {
    if (!(it->shape == wanted) || it->maxFrames != state.maxFrames) continue;
    // History restarts: both copies were dropped above, so the first pair is shown as the real frame.
    state.context = it->context;
    state.parked.erase(it);
    static std::atomic<bool> noted{false};
    if (!noted.exchange(true)) Line("back to a kept XeFG context (flags %u): the depth convention or motion changed back, no new init", flags);
    state.device = device;
    state.outputDesc = output;
    state.width = width;
    state.height = output.Height;
    state.format = output.Format;
    state.flags = flags;
    if (state.refused) {  // a shape in between was refused: this one works
      state.refused = false;
      ClearFailure();
    }
    return true;
  }
  if (state.contexts >= policy::kMaxContexts) {
    Fail("the game changed its output size too many times; restart the game");
    state.failed = true;
    return false;
  }
  state.device = device;
  ++state.contexts;
  if (!LoadContext(state.device.Get())) {
    state.failed = true;
    return false;
  }
  InitParams init{};
  init.width = width;
  init.height = output.Height;
  init.format = output.Format;
  init.flags = flags;
  init.maxFrames = state.maxFrames;
  init.creationMask = 1;
  init.visibleMask = 1;
  init.uiMode = 0;  // AUTO
  int result = 0;
  FollowAdapter(state.device.Get());
  uint64_t used_before = 0, used_after = 0, budget = 0;
  const bool measured = VideoMemory(used_before, budget);
  {
    tensor::InitScope programs(state.device.Get());
    result = Guarded(reinterpret_cast<unsigned char*>(state.fg) + kInitRva, state.context, &init, nullptr);
  }
  Line("init %ux%u format %d flags %u frames %u result %d, %u programs supplied", width, output.Height, static_cast<int>(output.Format), init.flags,
       init.maxFrames, result, model::ProgramsSupplied());
  if (measured && VideoMemory(used_after, budget))
    Line("init took %.0f MB of video memory (%.1f of %.1f GB in use now)", (static_cast<double>(used_after) - static_cast<double>(used_before)) / 1048576.0, static_cast<double>(used_after) / 1073741824.0,
         static_cast<double>(budget) / 1073741824.0);
  if (result != 0) {
    // Found out only here: the hook goes in long before the game's output format exists, so NVIDIA's generator is already gone.
    Fail(output.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "XeFG cannot use this game's scRGB HDR output (result " + std::to_string(result) + ")"
                                                         : "XeFG initialization returned " + std::to_string(result));
    state.context = nullptr;
    state.refused = true;
    state.refusedShape = wanted;
    return false;
  }
  if (state.refused) {
    state.refused = false;
    ClearFailure();
  }
  state.outputDesc = output;
  state.width = width;
  state.height = output.Height;
  state.format = output.Format;
  state.flags = flags;
  return true;
}

// True when this call produced what NGX expects.
bool Generate(ID3D12GraphicsCommandList* list, const Parameter* params) {
  auto& state = Get();
  if (state.failed) return false;
  auto* backbuffer = Resource(params, "DLSSG.Backbuffer");
  auto* interpolated = Resource(params, "DLSSG.OutputInterpolated");
  auto* real = Resource(params, "DLSSG.OutputReal");
  auto* depth = Resource(params, "DLSSG.Depth");
  auto* motion = Resource(params, "DLSSG.MVecs");
  if (backbuffer == nullptr || interpolated == nullptr || depth == nullptr || motion == nullptr) {
    NoteIdle(policy::Idle::MissingInputs);
    return false;
  }
  const auto requested = (std::max)(Value<unsigned int>(params, "DLSSG.MultiFrameCount", 1), 1u);
  const auto requestedIndex = std::clamp(Value<unsigned int>(params, "DLSSG.MultiFrameIndex", 1), 1u, requested);
  // Prepare sets `failed` itself when retrying cannot help.
  if (!Prepare(list, params, interpolated->GetDesc())) return false;
  const auto plan = policy::PlanFrames(requested, requestedIndex, state.maxFrames);
  const auto frameCount = plan.count, frameIndex = plan.index;
  if (plan.limited && g_frames_limit.exchange(state.maxFrames) == 0)
    Line("%u generated frames asked for, this model produces %u; the rest repeat the last one", requested, state.maxFrames);
  if (real != nullptr) Copy(list, real, kOutputState, backbuffer, kBackbufferState);
  // Past the model's limit: the last generated frame again, no new work.
  if (plan.repeat) {
    if (state.lastGenerated) Copy(list, interpolated, kOutputState, state.outputs[frameIndex - 1].Get(), kOutputState);
    else Copy(list, interpolated, kOutputState, backbuffer, kBackbufferState);
    g_repeated.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  auto* device = state.device.Get();
  // The real frame is captured once per pair; each generated frame only reads it.
  if (requestedIndex == 1) {
    state.retired.Collect(++state.pairs);
    const auto now = GetTickCount64();
    // After a pause the two real frames show unrelated moments.
    if (policy::PairIsStale(state.lastCaptureMs, now)) state.frames[state.current].valid = false;
    state.lastCaptureMs = now;
    state.current ^= 1;
    auto& next = state.frames[state.current];
    auto* hudless = Resource(params, "DLSSG.HUDLess");
    const uint32_t hint = hudless ? tagstates::GetExternalHud().hudless_state : UINT32_MAX;
    const auto hudless_state = hint == UINT32_MAX ? kInputState : static_cast<D3D12_RESOURCE_STATES>(hint);
    if (!Capture(device, list, next.backbuffer, backbuffer, kBackbufferState) || !Capture(device, list, next.depth, depth, kInputState) ||
        !Capture(device, list, next.motion, motion, kInputState) || !Capture(device, list, next.hudless, hudless, hudless_state)) {
      Fail("input copies");
      state.failed = true;
      return false;
    }
    auto& data = next.data;
    data = {};
    data.backbuffer = Describe(next.backbuffer.Get());
    data.depth = Describe(next.depth.Get());
    data.motion = Describe(next.motion.Get());
    MatchDepthAndMotion(params, data);
    data.hudless = Describe(next.hudless.Get());
    g_captured.fetch_add(1, std::memory_order_relaxed);
    if (next.hudless) g_hudless.fetch_add(1, std::memory_order_relaxed);
    void* projection = nullptr;
    if (params->Get("DLSSG.CameraViewToClip", &projection) == NGX_SUCCESS && projection != nullptr) std::memcpy(data.projection, projection, sizeof(data.projection));
    data.resolution[0] = static_cast<float>(state.width);
    data.resolution[1] = static_cast<float>(state.height);
    data.jitter[0] = Value<float>(params, "DLSSG.JitterOffsetX", 0.f);
    data.jitter[1] = Value<float>(params, "DLSSG.JitterOffsetY", 0.f);
    data.motionScale[0] = Value<float>(params, "DLSSG.MvecScaleX", 1.f);
    data.motionScale[1] = Value<float>(params, "DLSSG.MvecScaleY", 1.f);
    data.reset = Value<unsigned int>(params, "DLSSG.Reset", 0) != 0 ? 1 : 0;
    next.valid = true;
  }
  auto& next = state.frames[state.current];
  auto& previous = state.frames[state.current ^ 1];
  // Without a pair the real frame is shown again.
  bool generated = false;
  auto idle = policy::Idle::None;
  if (!previous.valid) idle = policy::Idle::NoPair;
  else if (next.data.reset != 0) idle = policy::Idle::GameReset;
  else if ((next.hudless != nullptr) != (previous.hudless != nullptr)) idle = policy::Idle::HudlessChanged;
  else {
    ExecuteParams execute{};
    execute.previous = previous.data;
    execute.next = next.data;
    ID3D12Resource* outputs[kMaxFrames]{};
    for (uint32_t i = 0; i < frameCount; ++i) {
      if (!state.outputs[i]) state.outputs[i] = Texture(device, state.outputDesc, kOutputState, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
      if (!state.outputs[i]) {
        Fail("output texture");
        state.failed = true;
        return false;
      }
      outputs[i] = state.outputs[i].Get();
    }
    const uint32_t bases[kMaxFrames * 2]{};
    execute.outputs = outputs;
    execute.outputBases = bases;
    execute.outputCount = static_cast<uint8_t>(frameCount);
    execute.uiComposition = 0;  // the back buffer alone; HSF's HUD handling is plan step 6
    execute.firstFrame = frameIndex - 1;
    execute.frameCount = 1;
    state.timer.Begin(device, list);
    int result = 0;
    uint32_t tag = 0;
    {
      tensor::ExecuteScope cores(state.device.Get(), list, {state.width, state.height, frameIndex - 1, frameCount});
      tag = cores.TimeTag();
      result = Guarded(reinterpret_cast<unsigned char*>(state.fg) + kExecuteRva, state.context, list, &execute);
    }
    state.timer.End(list, tag);
    if (result < 0) {
      idle = policy::Idle::ExecuteError;
      g_refused.fetch_add(1, std::memory_order_relaxed);
      Line("execute failed: %d", result);
      if (result == -100000) {
        Fail("XeFG crashed while generating a frame");
        state.failed = true;
      }
    } else {
      generated = result == 0;
      if (!generated) idle = policy::Idle::NoOutput;
      if (generated) g_last_generated_tick.store(GetTickCount64(), std::memory_order_relaxed);
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 4) Line("execute result %d", result);
    }
  }
  state.lastGenerated = generated;
  (generated ? g_made : g_repeated).fetch_add(1, std::memory_order_relaxed);
  NoteIdle(idle);
  if (generated) Copy(list, interpolated, kOutputState, state.outputs[frameIndex - 1].Get(), kOutputState);
  else Copy(list, interpolated, kOutputState, backbuffer, kBackbufferState);
  return true;
}

// The real frame in place of a generated one XeFG could not make: less smooth, never black.
bool ShowReal(ID3D12GraphicsCommandList* list, const Parameter* params) {
  auto* backbuffer = Resource(params, "DLSSG.Backbuffer");
  auto* interpolated = Resource(params, "DLSSG.OutputInterpolated");
  if (backbuffer == nullptr || interpolated == nullptr) return false;
  if (auto* real = Resource(params, "DLSSG.OutputReal")) Copy(list, real, kOutputState, backbuffer, kBackbufferState);
  Copy(list, interpolated, kOutputState, backbuffer, kBackbufferState);
  g_repeated.fetch_add(1, std::memory_order_relaxed);
  return true;
}
// For the hook inside DLSS-G's file: NVIDIA's path cannot take over there.
bool Evaluate(ID3D12GraphicsCommandList* list, const Parameter* params) {
  if (list == nullptr || params == nullptr) return false;
  return Generate(list, params) || ShowReal(list, params);
}

// ---- The hook (xmx_hook.hpp) ----
void LogParameters(const Parameter* params) {
  std::string text = "evaluate";
  for (const char* name : {"DLSSG.Backbuffer", "DLSSG.Depth", "DLSSG.MVecs", "DLSSG.HUDLess", "DLSSG.OutputInterpolated", "DLSSG.OutputReal"}) {
    ID3D12Resource* resource = Resource(params, name);
    if (resource == nullptr) {
      text += std::string(" ") + name + "=none";
      continue;
    }
    const auto desc = resource->GetDesc();
    text += std::string(" ") + name + "=" + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + "/" + std::to_string(static_cast<int>(desc.Format));
  }
  for (const char* name : {"DLSSG.MultiFrameIndex", "DLSSG.MultiFrameCount", "DLSSG.Reset"}) {
    unsigned int value = 0;
    if (params->Get(name, &value) == NGX_SUCCESS) text += std::string(" ") + name + "=" + std::to_string(value);
  }
  for (const char* name : {"DLSSG.MvecScaleX", "DLSSG.MvecScaleY", "DLSSG.JitterOffsetX", "DLSSG.JitterOffsetY"}) {
    float value = 0.f;
    if (params->Get(name, &value) == NGX_SUCCESS) text += std::string(" ") + name + "=" + std::to_string(value);
  }
  Line("%s", text.c_str());
}

using EvaluateFeatureFn = int(__cdecl*)(ID3D12GraphicsCommandList*, const void*, const Parameter*, void*);
constexpr int kSlots = 4;
hookpatch::HookSet g_hooks;  // one hook per nvngx_dlssg.dll copy, kept for the process
std::vector<HMODULE> g_seen;

int OnEvaluate(EvaluateFeatureFn real, ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback) {
  if (params != nullptr && g_evaluations_logged.fetch_add(1, std::memory_order_relaxed) < 4) LogParameters(params);
  g_last_evaluate_tick.store(GetTickCount64(), std::memory_order_relaxed);
  bool done = false;
  {
    IntelScope scope;
    done = Evaluate(list, params);
  }
  Stats();
  if (done) return NGX_SUCCESS;
  // Only for a call with no list or parameters: a pass-through here would leave a black image.
  return real != nullptr ? real(list, handle, params, callback) : NGX_FAIL;
}
// A process maps one nvngx_dlssg per location (game folder, DriverStore), and NGX may use any of them, so each module gets its own slot.
template <int N>
struct Slot {
  static inline EvaluateFeatureFn real = nullptr;
  static int __cdecl Hook(ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback) {
    return OnEvaluate(real, list, handle, params, callback);
  }
};
void* SlotHook(int slot) {
  switch (slot) {
    case 0: return reinterpret_cast<void*>(&Slot<0>::Hook);
    case 1: return reinterpret_cast<void*>(&Slot<1>::Hook);
    case 2: return reinterpret_cast<void*>(&Slot<2>::Hook);
    case 3: return reinterpret_cast<void*>(&Slot<3>::Hook);
    default: return nullptr;
  }
}
void** SlotReal(int slot) {
  switch (slot) {
    case 0: return reinterpret_cast<void**>(&Slot<0>::real);
    case 1: return reinterpret_cast<void**>(&Slot<1>::real);
    case 2: return reinterpret_cast<void**>(&Slot<2>::real);
    case 3: return reinterpret_cast<void**>(&Slot<3>::real);
    default: return nullptr;
  }
}

void HookLog(const char* text) { Line("%s", text); }

// Hooking behind another tool's hot-patch hook. Its hook runs the function's first 2-byte instruction itself, then jumps 2 bytes in. So a hook there is
// entered with that instruction done: for a push, one extra value sits above the return address. Two small stubs make up for it. entry: undo the
// instruction (pop the same register), then on to the slot's hook. real: do it again, then the moved bytes (the trampoline). Only a push of one register,
// or a 2-byte nop, is undone; anything else gives ok = false and XeMFG hooks in front as before. The instruction is read from the file on disk, since
// the tool's jump now covers it in memory.
struct BehindHotPatch {
  bool ok = false;
  uint8_t first[2] = {};
  void* entry = nullptr;
  void** real = nullptr;
};
// count bytes of a PE file at an RVA, through its section table.
bool ReadFileBytesAtRva(const wchar_t* path, uint32_t rva, uint8_t* out, uint32_t count) {
  const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const auto read_at = [file](uint32_t offset, void* to, uint32_t size) {
    LARGE_INTEGER at;
    at.QuadPart = offset;
    DWORD got = 0;
    return SetFilePointerEx(file, at, nullptr, FILE_BEGIN) && ReadFile(file, to, size, &got, nullptr) && got == size;
  };
  bool ok = false;
  IMAGE_DOS_HEADER dos{};
  IMAGE_NT_HEADERS64 nt{};
  if (read_at(0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE && read_at(static_cast<uint32_t>(dos.e_lfanew), &nt, sizeof(nt)) &&
      nt.Signature == IMAGE_NT_SIGNATURE) {
    const uint32_t sections = static_cast<uint32_t>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections && !ok; ++i) {
      IMAGE_SECTION_HEADER section{};
      if (!read_at(sections + i * static_cast<uint32_t>(sizeof(section)), &section, sizeof(section))) break;
      const uint32_t size = std::max<uint32_t>(section.Misc.VirtualSize, section.SizeOfRawData);
      if (rva >= section.VirtualAddress && rva + count <= section.VirtualAddress + size)
        ok = read_at(section.PointerToRawData + (rva - section.VirtualAddress), out, count);
    }
  }
  CloseHandle(file);
  return ok;
}

BehindHotPatch BehindHotPatchFor(HMODULE module, uint8_t* entry, int slot) {
  BehindHotPatch out;
  if (entry[0] != 0xEB || entry[1] != 0xF9 || entry[-5] != 0xE9) return out;
  wchar_t path[MAX_PATH];
  if (GetModuleFileNameW(module, path, MAX_PATH) == 0) return out;
  // Straight from the file: LoadLibraryEx as a data file hands back the module already loaded, jump and all.
  const uint32_t rva = static_cast<uint32_t>(entry - reinterpret_cast<uint8_t*>(module));
  if (!ReadFileBytesAtRva(path, rva, out.first, 2)) {
    Line("another tool's hot-patch hook is on the entry, but its first instruction could not be read from the file: XeMFG hooks in front of it");
    return out;
  }
  // push r (50-57), with a REX prefix (40 or 41) making it 2 bytes; or a 2-byte nop (66 90).
  uint8_t undo[2] = {};
  size_t undo_length = 0;
  if ((out.first[0] == 0x40 || out.first[0] == 0x41) && out.first[1] >= 0x50 && out.first[1] <= 0x57) {
    undo[0] = out.first[0];
    undo[1] = static_cast<uint8_t>(out.first[1] + 8);  // pop the same register
    undo_length = 2;
  } else if (!(out.first[0] == 0x66 && out.first[1] == 0x90)) {
    Line("another tool's hot-patch hook is on the entry, but its first instruction (%02x %02x) is not one XeMFG can step around: XeMFG hooks in front of it",
         out.first[0], out.first[1]);
    return out;
  }
  // Two stubs of 32 bytes, kept for the process: [undo][jmp [rip+0]][the hook's address] and [the instruction][jmp [rip+0]][the trampoline's address].
  // The hook patcher writes the trampoline's address straight into the second stub (`real`) before it patches the function.
  uint8_t* const stubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (stubs == nullptr) return out;
  static const uint8_t JUMP[6] = {0xFF, 0x25, 0, 0, 0, 0};
  uint8_t* p = stubs;
  std::memcpy(p, undo, undo_length);
  std::memcpy(p + undo_length, JUMP, 6);
  void* const hook = SlotHook(slot);
  std::memcpy(p + undo_length + 6, &hook, 8);
  p = stubs + 32;
  std::memcpy(p, out.first, 2);
  std::memcpy(p + 2, JUMP, 6);
  std::memset(p + 8, 0, 8);
  // The slot's own `real` is where OnEvaluate looks for the way into DLSS-G: it becomes the second stub.
  *SlotReal(slot) = p;
  FlushInstructionCache(GetCurrentProcess(), stubs, 64);
  out.entry = stubs;
  out.real = reinterpret_cast<void**>(p + 8);
  out.ok = true;
  return out;
}

// Called serially on the frame loop after discovery confirms the module.
void Attach(HMODULE module) {
  if (std::find(g_seen.begin(), g_seen.end(), module) != g_seen.end()) return;
  // A renamed Vulkan provider has no D3D12 entry and takes no slot.
  void* const entry = reinterpret_cast<void*>(GetProcAddress(module, "NVSDK_NGX_D3D12_EvaluateFeature"));
  if (entry == nullptr) return;
  g_seen.push_back(module);
  const std::string where = ModulePath(module);
  if (const std::string why = LoadOwnIntel(); !why.empty()) {
    Fail(why + ": plain DLSS-G");
    g_hooks_failed.fetch_add(1);
    return;
  }
  const int slot = static_cast<int>(g_seen.size()) - 1;
  if (slot >= kSlots) {
    g_hooks_failed.fetch_add(1);
    Line("no free slot for another copy of DLSS-G's generator: %s", where.c_str());
    return;
  }
  // NGX may unload a fallback copy; the hook's module stays mapped for the process.
  HMODULE pinned = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(module), &pinned);
  // Another tool's hot-patch hook already on the entry ("eb f9", a short jump back to a 5-byte jump before the function: MFG-Unlocker's). Hooked in front
  // of it (ChainHotPatch), XeMFG takes every call and that tool finds its jump changed, so MFG-Unlocker's menu waits for a DLSS-G pipeline for good. So XeMFG
  // goes behind it, 2 bytes in, where that tool's hook comes back after running the function's first instruction itself. BehindHotPatch says how, or no.
  void* target = entry;
  void* hook_function = SlotHook(slot);
  void** real = SlotReal(slot);
  if (const BehindHotPatch behind = BehindHotPatchFor(module, static_cast<uint8_t*>(entry), slot); behind.ok) {
    target = static_cast<uint8_t*>(entry) + 2;
    hook_function = behind.entry;
    real = behind.real;
    Line("another tool's hot-patch hook is on %s's entry (first instruction %02x %02x): XeMFG hooks 2 bytes in, behind it, so that tool sees each call first",
         where.c_str(), behind.first[0], behind.first[1]);
  }
  const bool hooked = g_hooks.Add("NVSDK_NGX_D3D12_EvaluateFeature", target, hook_function, real, &HookLog);
  (hooked ? g_hooks_installed : g_hooks_failed).fetch_add(1);
  Line("slot %d %s %s", slot, hooked ? "hooked" : "could not hook", where.c_str());
}

// ---- The hook on NGX itself, and who makes the frames (the live switch) ----
// The hooks above are inside nvngx_dlssg.dll, and NVIDIA's generation does not work any more once they are in. These are one step earlier, on the driver's
// _nvngx.dll, which every frame generation call passes on its way there: NVIDIA's generator is left as it is, so each real frame's call can go to it or to
// XeFG, and the player can change that while the game runs. The place is where dashdogy's MFG-Unlocker (MIT) switches too ("genswap"). There the frame
// generation feature is made again for each switch; HSF lets NVIDIA's feature live on beside XeFG, as it always did, and tells it to forget its history when
// it takes over. So a switch needs nothing from Streamline, the game or the route.
using CreateFeatureFn = int(__cdecl*)(ID3D12GraphicsCommandList*, int, const Parameter*, void**);
CreateFeatureFn g_real_runtime_create = nullptr;
EvaluateFeatureFn g_real_runtime_evaluate = nullptr;
EvaluateFeatureFn g_real_runtime_evaluate_c = nullptr;
enum class Runtime { waiting, hooked, impossible };
std::atomic<Runtime> g_runtime{Runtime::waiting};
std::atomic<bool> g_broken{false};  // XeFG cannot make frames here (a failure, or a picture it refuses): DLSS-G makes them, whatever is wanted

// Which handles are frame generation's, from CreateFeature. One made before the hooks were in: Streamline gives DLSS and frame generation one parameter
// block, so a call that has frame generation's entries is only surely one when it has no upscaler's entries.
constexpr int FEATURE_FRAME_GENERATION = 11;
struct Handle {
  const void* handle;
  bool generation;
};
SRWLOCK g_handles_lock = SRWLOCK_INIT;
Handle g_handles[64];
int g_handles_next = 0;
std::atomic<HandleFeatureFunction> g_handle_feature{nullptr};
std::atomic<uint64_t> g_unsure_since{0};  // calls that could be either come, and none that is surely frame generation has
std::atomic<bool> g_generation_seen{false};
void RememberHandle(const void* handle, bool generation) {
  if (handle == nullptr) return;
  AcquireSRWLockExclusive(&g_handles_lock);
  Handle* slot = nullptr;
  for (Handle& h : g_handles)
    if (h.handle == handle) slot = &h;
  // Frame generation is made once and used all game long, so newer features do not push it out (unless there is nothing else).
  for (size_t tries = 0; slot == nullptr; ++tries) {
    Handle& oldest = g_handles[g_handles_next];
    g_handles_next = (g_handles_next + 1) % static_cast<int>(std::size(g_handles));
    if (!oldest.generation || tries >= std::size(g_handles)) slot = &oldest;
  }
  *slot = {handle, generation};
  ReleaseSRWLockExclusive(&g_handles_lock);
}
bool IsGeneration(const void* handle, const Parameter* params) {
  if (handle == nullptr || params == nullptr) return false;
  int known = -1;
  AcquireSRWLockShared(&g_handles_lock);
  for (const Handle& h : g_handles)
    if (h.handle == handle) known = h.generation ? 1 : 0;
  ReleaseSRWLockShared(&g_handles_lock);
  if (known >= 0) return known != 0;
  unsigned int enabled = 0;
  if (params->Get("DLSSG.EnableInterp", &enabled) != NGX_SUCCESS || Resource(params, "DLSSG.OutputInterpolated") == nullptr) return false;
  const HandleFeatureFunction made = g_handle_feature.load(std::memory_order_acquire);
  const int feature = made != nullptr ? made(handle) : -1;
  if (feature >= 0 && feature != FEATURE_FRAME_GENERATION) return false;
  if (feature < 0 && Resource(params, "MotionVectors") != nullptr) {
    if (!g_generation_seen && g_unsure_since == 0) {
      g_unsure_since = GetTickCount64();
      Line("a call for a feature made before the hooks: DLSS or frame generation, it does not say which. Left alone");
    }
    return false;
  }
  RememberHandle(handle, true);
  Line("frame generation was already running: found by its call");
  return true;
}

int __cdecl RuntimeCreate(ID3D12GraphicsCommandList* list, int feature, const Parameter* params, void** handle) {
  const int result = g_real_runtime_create(list, feature, params, handle);
  if (result == NGX_SUCCESS && handle != nullptr) RememberHandle(*handle, feature == FEATURE_FRAME_GENERATION);
  return result;
}

// A frame generation call to NVIDIA. history false: what NVIDIA's generator remembers is from before XeFG's turn, so it starts over.
int ByNvidia(EvaluateFeatureFn real, ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback, bool history) {
  unsigned int before = 0;
  if (history || params->Get("DLSSG.Reset", &before) != NGX_SUCCESS || before != 0) return real(list, handle, params, callback);
  auto* const block = const_cast<Parameter*>(params);
  block->Set("DLSSG.Reset", 1u);
  const int result = real(list, handle, params, callback);
  block->Set("DLSSG.Reset", before);
  return result;
}

// One owner for all the generated frames of a real frame, picked at the first of them. Called from the thread that presents.
int RuntimeCall(EvaluateFeatureFn real, ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback) {
  // Inside a call already: NGX, or a tool between, calls one of the hooked functions again for the same frame. The lock below is held by this very thread then.
  static thread_local bool inside = false;
  if (inside || list == nullptr || !IsGeneration(handle, params)) return real(list, handle, params, callback);
  g_generation_seen.store(true, std::memory_order_relaxed);
  static std::mutex one;  // only for a game that makes frames on two threads at once
  std::lock_guard guard(one);
  struct Inside {
    Inside() { inside = true; }
    ~Inside() { inside = false; }
  } const in_here;
  static bool by_xefg = false, by_anr = false, started = false, nvidia_history = true, anr_history = false;
  auto& state = Get();
  const bool first = Value<unsigned int>(params, "DLSSG.MultiFrameIndex", 1) <= 1;
  if (first) {
    const bool before = by_xefg;
    by_xefg = Wanted(ENGINE_XEMFG) && g_preflight_passed;
    by_anr = Wanted(ENGINE_ANR) && anr::Ready(list, params);
    if (by_xefg && !before)
      for (Copies& frame : state.frames) frame.valid = false;  // from before NVIDIA's turn
  }
  bool done = false;
  if (by_xefg) {
    if (g_evaluations_logged.fetch_add(1, std::memory_order_relaxed) < 4) LogParameters(params);
    g_last_evaluate_tick.store(GetTickCount64(), std::memory_order_relaxed);
    LoadOwnIntel();  // before the scope, which needs what it makes. Done already unless the hook went in for ANR
    {
      IntelScope scope;
      done = Generate(list, params);
      const bool broken = !done && (state.failed || state.refused);
      g_broken.store(broken, std::memory_order_relaxed);
      if (first && broken) by_xefg = false;  // NVIDIA's from this real frame on
      else if (!done) done = ShowReal(list, params);
    }
    Stats();
  }
  static int last = ENGINE_DLSSG;
  const int maker = by_anr ? ENGINE_ANR : by_xefg ? ENGINE_XEMFG : ENGINE_DLSSG;
  if (first && (!started || maker != last)) {
    started = true;
    last = maker;
    if (g_log != nullptr) g_log((std::string("FG ENGINE: now making the frames: ") + ENGINE_NAMES[maker]).c_str());
  }
  if (by_anr) {
    // Every call of the first real frame after another engine's turn starts over, not only the first.
    static bool anr_restart = false;
    if (first) {
      anr_restart = !anr_history;
      anr_history = true;
      if (g_evaluations_logged.fetch_add(1, std::memory_order_relaxed) < 4) LogParameters(params);
      g_captured.fetch_add(1, std::memory_order_relaxed);
      if (Resource(params, "DLSSG.HUDLess") != nullptr) g_hudless.fetch_add(1, std::memory_order_relaxed);
    }
    nvidia_history = false;
    g_last_evaluate_tick.store(GetTickCount64(), std::memory_order_relaxed);
    const bool made = anr::Evaluate(list, params, anr_restart);
    if (made) {
      g_made.fetch_add(1, std::memory_order_relaxed);
      g_last_generated_tick.store(GetTickCount64(), std::memory_order_relaxed);
    }
    AnrStats();
    if (made || ShowReal(list, params)) return NGX_SUCCESS;
    return real(list, handle, params, callback);
  }
  if (first) anr_history = false;
  if (by_xefg) {
    nvidia_history = false;
    if (done) return NGX_SUCCESS;
    return real(list, handle, params, callback);
  }
  static bool restart = false;  // the whole of this real frame's calls start over, not only the first
  if (first) {
    restart = !nvidia_history;
    nvidia_history = true;
  }
  return ByNvidia(real, list, handle, params, callback, !restart);
}
int __cdecl RuntimeEvaluate(ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback) {
  return RuntimeCall(g_real_runtime_evaluate, list, handle, params, callback);
}
int __cdecl RuntimeEvaluateC(ID3D12GraphicsCommandList* list, const void* handle, const Parameter* params, void* callback) {
  return RuntimeCall(g_real_runtime_evaluate_c, list, handle, params, callback);
}

// From the frame loop, once XeMFG is wanted. The names are XeMFG's own: the NGX readers hook the same functions under theirs, and the patcher tells hooks apart by name.
void HookRuntime() {
  HMODULE module = GetModuleHandleW(L"_nvngx.dll");
  if (module == nullptr) module = GetModuleHandleW(L"nvngx.dll");
  if (module == nullptr) return;  // DLSS-G cannot run without it, so it is still to come
  if (const std::string why = Wanted(ENGINE_XEMFG) ? LoadOwnIntel() : std::string(); !why.empty()) {
    Fail(why + ": plain DLSS-G");
    g_preflight_passed = false;
    return;
  }
  // HSF stays loaded from here on. ReShade can unload its add-ons while the game goes on, and both NGX's calls and what HSF puts into libxess_fg.dll
  // (xmx_model.cpp) lead into HSF's code. ReShade gets HSF back through AddonInit.
  HMODULE pinned = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&HookRuntime), &pinned)) {
    Fail("HSF could not keep itself loaded: plain DLSS-G");
    g_preflight_passed = false;
    return;
  }
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(module), &pinned);
  const auto add = [module](const char* name, const char* function, void* hook, void** real) {
    auto* const entry = reinterpret_cast<uint8_t*>(GetProcAddress(module, function));
    if (entry == nullptr) return false;
    return g_hooks.Add(name, entry, hook, real, &HookLog);
  };
  // Create first, so no feature is made unseen between the two. In front of MFG-Unlocker's hook on the same functions, not behind it as in Attach: it checks
  // the code after its own hook and turns frame generation off when that changed. It then counts no calls while XeMFG makes the frames, which only shows in its
  // status file.
  const bool create = add("XeMFG_Create", "NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(&RuntimeCreate), reinterpret_cast<void**>(&g_real_runtime_create));
  const bool evaluate = add("XeMFG_Evaluate", "NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(&RuntimeEvaluate), reinterpret_cast<void**>(&g_real_runtime_evaluate));
  add("XeMFG_EvaluateC", "NVSDK_NGX_D3D12_EvaluateFeature_C", reinterpret_cast<void*>(&RuntimeEvaluateC), reinterpret_cast<void**>(&g_real_runtime_evaluate_c));
  g_runtime = evaluate ? Runtime::hooked : Runtime::impossible;
  Line(evaluate ? "hooked NGX (%s)%s: the engine can be switched while the game runs"
                : "could not hook NGX (%s)%s: XeMFG goes into DLSS-G's own file, and switching needs a restart",
       ModulePath(module).c_str(), create ? "" : ", its CreateFeature not");
}

}  // namespace

bool IsGenerator(HMODULE module);

void SetRunsOn(int runs_on) { tensor::SetMode(runs_on == RUNS_ON_SHADERS ? tensor::SHADERS : tensor::TENSOR); }

namespace {
// Another engine than DLSS-G is asked for, at the start or by a pick in the menu: its files are checked.
void GetReady(int engine) {
  if (engine == ENGINE_ANR) {
    if (!anr::Preflight() && g_log != nullptr) g_log("ANR: its files are not in HSF_anr: plain DLSS-G for now");
    return;
  }
  static bool cores = false;
  if (!cores) {
    cores = true;
    tensor::Configure(static_cast<tensor::Mode>(RunsOnFromIni((std::wstring(g_folder) + L"\\HSF.ini").c_str())), &Line);
  }
  if (!Preflight()) Line("plain DLSS-G for now");
}
}  // namespace

void SetHandleFeature(HandleFeatureFunction feature) { g_handle_feature.store(feature, std::memory_order_release); }

bool SetEngine(int engine) {
  if (!g_configured || engine < 0 || engine >= ENGINES) return false;
  if (g_engine == engine) return true;
  if (g_hooks_installed > 0) return false;  // inside DLSS-G's own file: NVIDIA's generation is gone for this run
  if (engine == ENGINE_XEMFG && !g_preflight_passed) ClearFailure();
  if (engine == ENGINE_ANR) anr::TryAgain();
  if (engine != ENGINE_DLSSG) GetReady(engine);
  g_engine.store(engine, std::memory_order_release);
  return true;
}

void Configure(int engine, const wchar_t* intel_folder, LogFunction log) {
  static std::mutex configure_lock;
  std::lock_guard guard(configure_lock);
  if (g_configured) return;
  g_configured = true;
  g_log = log;
  g_engine = engine >= 0 && engine < ENGINES ? engine : ENGINE_DLSSG;
  if (intel_folder != nullptr) wcsncpy_s(g_folder, intel_folder, _TRUNCATE);
  wcsncpy_s(g_intel_folder, g_folder, _TRUNCATE);
  const std::wstring streamline = std::wstring(g_folder) + L"\\HSF_streamline";
  if (GetFileAttributesW((streamline + L"\\libxess_fg.dll").c_str()) != INVALID_FILE_ATTRIBUTES) wcsncpy_s(g_intel_folder, streamline.c_str(), _TRUNCATE);
  anr::Configure(g_folder, log);
  if (Wanted(ENGINE_ANR)) {
    if (g_log != nullptr) g_log("ANR: FgEngine=anr (EXPERIMENTAL): ANR FG in place of NVIDIA's generator, inside DLSS-G");
    GetReady(ENGINE_ANR);
  }
  if (!Wanted(ENGINE_XEMFG)) return;
  Line("FgEngine=xemfg (EXPERIMENTAL): Intel's XeSS frame generation in place of NVIDIA's, inside DLSS-G");
  GetReady(ENGINE_XEMFG);
}

// The name a DLL gave itself when it was built, from its export directory in memory. The NVIDIA App's DLSS-G override loads NVIDIA's
// generator from NGX\models\dlssg\...\160_E658700.bin: same exports, but a file name XeMFG would never match. Its export name is still
// nvngx_dlssg.dll.
bool IsGenerator(HMODULE module) {
  if (GetProcAddress(module, anr::OWN_EXPORT) != nullptr) return false;  // ANR's file has NVIDIA's name
  wchar_t name[MAX_PATH] = L"";
  if (GetModuleBaseNameW(GetCurrentProcess(), module, name, MAX_PATH) != 0 && _wcsicmp(name, L"nvngx_dlssg.dll") == 0) return true;
  __try {
    const auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    if (exports->Name == 0) return false;
    return _strnicmp(reinterpret_cast<const char*>(base + exports->Name), "nvngx_dlssg.dll", 16) == 0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void Poll() {
  if (Wanted(ENGINE_DLSSG) || g_runtime == Runtime::hooked || !(Wanted(ENGINE_ANR) ? anr::Snapshot().preflight : g_preflight_passed.load())) return;
  if (g_runtime == Runtime::waiting) {
    HookRuntime();
    return;
  }
  if (!Wanted(ENGINE_XEMFG)) return;  // ANR only works from the hook on NGX
  // The way before the live switch: a hook in each copy of DLSS-G's file.
  static bool looking = false;
  if (!looking) {
    looking = true;
    Line(discovery::Start(IsGenerator) ? "generator discovery: initial scan and DLL load notifications" : "generator discovery: DLL load notifications unavailable, using background polling");
  }
  discovery::Poll(Attach);
}

void StopDiscovery() { discovery::Stop(); }

Status Snapshot() {
  Status s;
  s.engine = g_engine;
  s.wanted = s.engine != ENGINE_DLSSG;
  s.preflight = g_preflight_passed;
  s.live = g_runtime != Runtime::impossible;
  s.hooked = !s.wanted ? 0 : g_runtime == Runtime::hooked ? (g_broken.load(std::memory_order_relaxed) || !s.preflight ? 0 : 1) : g_hooks_installed.load();
  const uint64_t tick = g_last_generated_tick.load(std::memory_order_relaxed);
  s.generating = s.wanted && tick != 0 && GetTickCount64() - tick < 2000;
  s.max_frames = g_max_frames.load(std::memory_order_relaxed);
  s.published = g_published.load();
  if (s.engine == ENGINE_ANR) {
    const anr::Status anr = anr::Snapshot();
    s.preflight = anr.preflight;
    s.published = anr.ready;
    s.starting = anr.starting;
    s.max_frames = anr.max_frames;
    s.hooked = g_runtime == Runtime::hooked && !anr.failed ? 1 : 0;
    strncpy_s(s.failure, g_runtime == Runtime::impossible ? "NGX could not be hooked in this game" : anr.failure.c_str(), _TRUNCATE);
    return s;
  }
  std::string failure, model;
  {
    std::lock_guard guard(g_failure_lock);
    failure = g_failure;
    model = g_model_note;
  }
  strncpy_s(s.model, model.c_str(), _TRUNCATE);
  const tensor::Status cores = tensor::Snapshot();
  s.tensor = cores.mode == tensor::SHADERS                        ? Status::TENSOR_SHADERS
             : cores.state == tensor::Status::State::off          ? Status::TENSOR_OFF
             : cores.state == tensor::Status::State::waiting      ? Status::TENSOR_WAITING
             : !cores.decided                                     ? Status::TENSOR_MEASURING
             : cores.shaders_faster                               ? Status::TENSOR_SLOWER
                                                                  : Status::TENSOR_ON;
  if (cores.mode == tensor::TENSOR && cores.decided) s.shader_ms = cores.milliseconds[0], s.tensor_ms = cores.milliseconds[1];
  strncpy_s(s.tensor_why, cores.why, _TRUNCATE);
  // Only with no hook at all is this a failure to start; one hooked copy still generates.
  if (failure.empty() && s.hooked == 0 && g_hooks_failed.load() > 0) failure = "the hook on DLSS-G's generator could not be installed";
  // The game started frame generation before HSF looked, and its calls cannot be told from DLSS's.
  if (const uint64_t since = g_unsure_since; failure.empty() && s.hooked != 0 && !g_generation_seen && since != 0 && GetTickCount64() - since > 3000) {
    failure = "frame generation started before XeMFG was in place, restart the game";
    s.hooked = 0;
  }
  strncpy_s(s.failure, failure.c_str(), _TRUNCATE);
  return s;
}

}  // namespace hsf::xmx
