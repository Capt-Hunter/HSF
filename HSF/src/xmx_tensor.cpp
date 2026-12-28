// See xmx_tensor.h. Ported from MFG Unlocker by dashdogy (MIT), commit 7539537.
#include "xmx_tensor.h"
#include "xmx_tensor_choice.h"

#include <bcrypt.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "../shaders/xemfg_tensor/xefg_cuda_params.h"
#include "xmx_tensor_resource.h"

#pragma comment(lib, "bcrypt.lib")

namespace hsf::xmx::tensor {
namespace {

// ---- The programs (cuda_layers.h) ----
// Each binds root parameter 0 = table (t0, [t4,] u0), 1 = table (t1, t2, t3) and 2 = root constants.
enum class Family : uint8_t { pool, decoder, flow };
constexpr uint32_t kFlowConstants = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 9) | (1u << 10);
struct Layer {
  const char* sha256;
  const char* kernel;
  Family family;
  uint16_t group_width, group_height;  // output positions of one thread group of XeFG's program
  uint16_t groups_z;                   // its Dispatch's z
  uint16_t tile_width, tile_height;    // output positions of one block of the kernel
  uint16_t grid_z;                     // the kernel's z
  uint32_t constants;                  // root constants the program reads, a bit each
};
constexpr Layer kLayers[] = {
    {"8c2efb9e955f39379a91887ed3d90412c4b7ae2c142a874e3da5f699de197f7c", "L_aa016078", Family::pool, 16, 16, 1, 8, 16, 1, 0},
    {"aac1354a8004fe0aae02947a372f622a84b8d61c1691fc77d7fddedaf74ad36b", "L_198d6bf8", Family::pool, 4, 16, 1, 8, 8, 1, 0},
    {"ba5c8b9ea1aa3aa3ce12acb4c2ff4c7c32d2bccab304c539246ad83f737523a0", "L_dcd8becf", Family::pool, 4, 8, 1, 8, 16, 2, 0},
    {"40e159414d5b839ba7e0e07cbf8ff4ef425ee026c216b2928ef3bb6dd0e20d40", "L_efbe3788", Family::pool, 8, 4, 1, 8, 8, 4, 0},
    {"fea66ef764b267613725fd37be22dc279b23280ffa132e53c285a798ac27df5e", "L_50f0c205", Family::pool, 16, 16, 1, 16, 4, 4, 0},
    {"51f5754a8f4dd34791351f2156f121c4cf119a5fae63bce76266a66b7a097d9a", "L_a3c3caa1", Family::pool, 16, 8, 1, 16, 8, 1, 0},
    {"8cffea0f51779e7ddea756043802e9635d6b853d6aee2176ffb1f25a605750c0", "L_9481d452", Family::pool, 8, 8, 1, 16, 16, 1, 0},
    {"3cdf1a4746fc91bf161f320e0256dbbccc954e774add6ac53caf50b7d1be69f7", "L_06e97933", Family::pool, 8, 8, 1, 16, 16, 1, 0},
    {"01c8beac27d3f3f82ecba8f3dc2d9d8b60d4c175a41df3c24a24e8643f5578f5", "L_3ed03daf", Family::decoder, 16, 32, 1, 16, 16, 1, 3},
    {"8291bbc36b1100b07d0788f35a3a9fadfbfcc2267ff0ccb7afb114d76f5d69fe", "L_748b0baf", Family::decoder, 8, 16, 1, 16, 8, 1, 3},
    {"a60f7488872a675d66afd2bec02b0b89e3cc38c1c4ed1d25d745a7b2fe677412", "L_cb391582", Family::decoder, 32, 8, 1, 16, 16, 1, 3},
    {"09887269759ef4d7588315f29e71126c899fde79f9edb336eedd598c662d4aea", "L_flow16_acc17", Family::flow, 8, 8, 4, 16, 8, 2, kFlowConstants},
    {"1bebcab193714ee264da7dc0a96e313d74ad4c71017fdea5314c8b07f6b56394", "L_flow16_acc17", Family::flow, 8, 8, 4, 16, 8, 2, kFlowConstants},
    {"13abff5d769ef56f99cb9ee7825968872e28395d77a6d344053c06cb08b8064c", "L_3453044", Family::flow, 8, 8, 4, 16, 8, 2, kFlowConstants},
    // HSF's own find: the same program as 09887269 but for its sums, held to 18 bits instead of 17, as this kernel does.
    {"aaf10e72d48ec8bb53a355aa85dfdb6dbecf8635a1ed138bea6b1b6a9b03f16b", "L_3453044", Family::flow, 8, 8, 4, 16, 8, 2, kFlowConstants},
};

// ---- NVIDIA's driver (NVAPI, interface ids from nvapi_interface.h) ----
struct DescriptorObject {
  size_t size_in, size_out;
  ID3D12Device* device;
  int type;
  D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
  uint64_t handle;
};
static_assert(sizeof(DescriptorObject) == 48 && offsetof(DescriptorObject, descriptor) == 32);
constexpr int kSurface = 0, kTexture = 1;
struct ArchInfo {
  uint32_t version, architecture, implementation, revision;
};
struct Nvapi {
  int(__cdecl* initialize)();
  int(__cdecl* create)(ID3D12Device*, const void*, uint32_t, uint32_t, uint32_t, uint32_t, const char*, void**);
  int(__cdecl* launch)(ID3D12GraphicsCommandList*, void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t);
  int(__cdecl* object)(DescriptorObject*);
  int(__cdecl* gpus)(void* handles[64], uint32_t* count);
  int(__cdecl* arch)(void* gpu, ArchInfo* info);
};
Nvapi g_nvapi{};

// The driver can fault inside these calls (seen by the author on an RTX 2060, in nvcuda64.dll). A fault counts as a failed call.
constexpr int kFault = 0x7FFFFFFF;
int Create(ID3D12Device* device, const void* data, uint32_t size, const char* name, void** kernel) noexcept {
  __try {
    return g_nvapi.create(device, data, size, 128, 1, 1, name, kernel);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return kFault;
  }
}
int LaunchKernel(ID3D12GraphicsCommandList* list, void* kernel, uint32_t x, uint32_t y, uint32_t z, const XefgCudaParams& params) noexcept {
  __try {
    return g_nvapi.launch(list, kernel, x, y, z, &params, sizeof(params));
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return kFault;
  }
}
int Object(DescriptorObject* request) noexcept {
  __try {
    return g_nvapi.object(request);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return kFault;
  }
}

// ---- State ----
bool g_configured = false;  // XeMFG was asked for
std::atomic<int> g_mode{TENSOR};
Choice g_choice;  // the test of both, on XeFG's thread; what others read is in the three below
std::atomic<bool> g_decided{false}, g_shaders_faster{false};
std::atomic<float> g_milliseconds[2]{};
LogFunction g_log = nullptr;
std::atomic<Status::State> g_state{Status::State::waiting};
std::atomic<uint64_t> g_launches{0}, g_fallbacks{0};
std::mutex g_lock;  // g_why, g_layers
std::string g_why;
std::unordered_map<ID3D12PipelineState*, uint8_t> g_layers;  // XeFG's pipelines: place in kLayers + 1

void Off(const std::string& why) {
  {
    std::lock_guard guard(g_lock);
    g_why = why;
  }
  if (g_state.exchange(Status::State::off) != Status::State::off && g_log != nullptr) g_log("tensor cores not used, XeFG's own shaders run: %s", why.c_str());
}

// Who wrote an object's functions. Windows' own Direct3D and ReShade's wrapper around it are known to work with a copied table and with NVAPI.
// Any other wrapper (a debugger, another tool) is not tried. owner: the file's name, for the log.
bool IsKnown(void* object, int slot, std::string& owner) {
  HMODULE module = nullptr;
  char path[MAX_PATH] = "";
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>((*static_cast<void***>(object))[slot]), &module) ||
      GetModuleFileNameA(module, path, MAX_PATH) == 0) {
    owner = "unknown";
    return false;
  }
  const char* const slash = std::strrchr(path, 0x5C);  // the last backslash
  owner = slash != nullptr ? slash + 1 : path;
  return _stricmp(owner.c_str(), "D3D12Core.dll") == 0 || _stricmp(owner.c_str(), "d3d12.dll") == 0 || GetProcAddress(module, "ReShadeVersion") != nullptr;
}

// A copy of an object's function table. `real` stays the object's own.
struct Table {
  static constexpr size_t kSlots = 128;
  void** real = nullptr;
  std::array<void*, kSlots> copy{};
  // Copies as many slots as are readable across contiguous committed pages; false when that is not even `least`.
  bool Take(void* object, size_t least) {
    void** const table = *static_cast<void***>(object);
    if (table == copy.data()) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(table);
    size_t readable_bytes = 0;
    while (readable_bytes < kSlots * sizeof(void*)) {
      MEMORY_BASIC_INFORMATION info{};
      if (VirtualQuery(reinterpret_cast<const void*>(start + readable_bytes), &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT) break;
      if ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
          (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0)
        break;
      const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
      if (end <= start + readable_bytes) break;
      readable_bytes = end - start;
    }
    const size_t count = std::min<size_t>(readable_bytes / sizeof(void*), kSlots);
    if (count < least) return false;
    real = table;
    std::memcpy(copy.data(), table, count * sizeof(void*));
    return true;
  }
  void Put(void* object) { InterlockedExchangePointer(reinterpret_cast<void* volatile*>(object), copy.data()); }
  // Only when it is still there: Direct3D may move a list to another table of its own.
  void Remove(void* object) {
    InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(object), real, copy.data());
  }
};
std::mutex g_table_mutex;

// ---- XeFG's pipelines ----
std::string Sha256(const void* data, size_t size) {
  unsigned char digest[32]{};
  static BCRYPT_ALG_HANDLE algorithm = [] {
    BCRYPT_ALG_HANDLE handle = nullptr;
    return BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 ? handle : nullptr;
  }();
  if (algorithm == nullptr || BCryptHash(algorithm, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size), digest, sizeof(digest)) < 0) return {};
  std::string text(64, '0');
  for (size_t i = 0; i < 32; ++i) {
    text[i * 2] = "0123456789abcdef"[digest[i] >> 4];
    text[i * 2 + 1] = "0123456789abcdef"[digest[i] & 15];
  }
  return text;
}

constexpr int kCreateComputePipelineState = 11;
Table g_device_table;
// XeFG makes its pipelines on threads of its own during Init. The game's threads may come through here too: theirs match no program.
HRESULT STDMETHODCALLTYPE OnCreateCompute(ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID id, void** out) {
  using Function = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
  const HRESULT hr = reinterpret_cast<Function>(g_device_table.real[kCreateComputePipelineState])(self, desc, id, out);
  if (FAILED(hr) || desc == nullptr || out == nullptr || *out == nullptr || id != __uuidof(ID3D12PipelineState)) return hr;
  uint8_t layer = 0;
  // The programs are 10 to 100 KB; hashing anything else is wasted.
  if (desc->CS.pShaderBytecode != nullptr && desc->CS.BytecodeLength >= 8 * 1024 && desc->CS.BytecodeLength <= 128 * 1024) {
    const std::string hash = Sha256(desc->CS.pShaderBytecode, desc->CS.BytecodeLength);
    for (size_t i = 0; i < std::size(kLayers); ++i)
      if (hash == kLayers[i].sha256) layer = static_cast<uint8_t>(i + 1);
  }
  std::lock_guard guard(g_lock);
  auto* const state = static_cast<ID3D12PipelineState*>(*out);
  if (layer != 0) g_layers[state] = layer;
  else g_layers.erase(state);  // an address used before by a pipeline that is gone
  return hr;
}

// ---- The kernels ----
ID3D12Device* g_device = nullptr;  // the kernels belong to it
UINT g_increment = 0;
std::array<void*, std::size(kLayers)> g_kernels{};

bool LoadNvapi(std::string& why) {
  wchar_t path[MAX_PATH] = L"";
  const UINT length = GetSystemDirectoryW(path, MAX_PATH);
  if (length == 0 || length + 13 > MAX_PATH) return why = "the System32 folder was not found", false;
  wcscat_s(path, L"\\nvapi64.dll");  // by full path: never a copy in the game's folder
  const HMODULE module = LoadLibraryExW(path, nullptr, 0);
  using Query = void*(__cdecl*)(uint32_t);
  const auto query = module != nullptr ? reinterpret_cast<Query>(GetProcAddress(module, "nvapi_QueryInterface")) : nullptr;
  if (query == nullptr) return why = "no NVIDIA driver interface (nvapi64.dll)", false;
  const auto take = [&](uint32_t id, auto& function) {
    function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(query(id));
    return function != nullptr;
  };
  if (!take(0x0150E828, g_nvapi.initialize) || !take(0x1DC7261F, g_nvapi.create) || !take(0x5C52BB86, g_nvapi.launch) || !take(0x0DDAC234, g_nvapi.object) ||
      !take(0xE5AC921F, g_nvapi.gpus) || !take(0xD8265D24, g_nvapi.arch))
    return why = "this NVIDIA driver is too old for it", false;
  if (g_nvapi.initialize() != 0) return why = "NVIDIA's driver interface did not start", false;
  return true;
}

// Every NVIDIA card in the PC must be an RTX one: a GTX 16 runs the same machine code as an RTX 20 but has no tensor cores.
bool CardsFit(std::string& why) {
  void* gpus[64]{};
  uint32_t count = 0;
  if (g_nvapi.gpus(gpus, &count) != 0 || count == 0) return why = "the graphics card could not be read", false;
  for (uint32_t i = 0; i < count; ++i) {
    ArchInfo info{sizeof(ArchInfo) | (2u << 16), 0, 0, 0};
    if (g_nvapi.arch(gpus[i], &info) != 0) return why = "the graphics card could not be read", false;
    const bool turing = info.architecture == 0x160 && (info.implementation == 2 || info.implementation == 4 || info.implementation == 6);
    const bool ampere = info.architecture == 0x170 && info.implementation != 0;  // 0 is the A100, another machine code
    if (!turing && !ampere && info.architecture != 0x190 && info.architecture != 0x1B0) {
      char text[96];
      snprintf(text, sizeof(text), "no kernels for this graphics card (architecture 0x%x, chip %u)", info.architecture, info.implementation);
      return why = text, false;
    }
  }
  return true;
}

// All kernels, once per device. Nothing of XeFG is touched before this worked.
bool MakeKernels(ID3D12Device* device, std::string& why) {
  if (g_nvapi.initialize == nullptr && !LoadNvapi(why)) return false;
  if (g_device == nullptr && !CardsFit(why)) return false;
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&g_nvapi), &self);
  const HRSRC resource = FindResourceW(self, MAKEINTRESOURCEW(HSF_XEMFG_TENSOR), MAKEINTRESOURCEW(10));  // RT_RCDATA
  const HGLOBAL loaded = resource != nullptr ? LoadResource(self, resource) : nullptr;
  const void* const data = loaded != nullptr ? LockResource(loaded) : nullptr;
  if (data == nullptr) return why = "the kernels are missing from HSF's file", false;
  LARGE_INTEGER begin, end, frequency;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&begin);
  std::array<void*, std::size(kLayers)> kernels{};
  for (size_t i = 0; i < std::size(kLayers); ++i) {
    for (size_t j = 0; j < i; ++j)
      if (std::string_view(kLayers[i].kernel) == kLayers[j].kernel) kernels[i] = kernels[j];
    if (kernels[i] != nullptr) continue;
    const int result = Create(device, data, SizeofResource(self, resource), kLayers[i].kernel, &kernels[i]);
    if (result != 0 || kernels[i] == nullptr) {
      char text[120];
      if (result == kFault) snprintf(text, sizeof(text), "NVIDIA's driver crashed while it made kernel %s", kLayers[i].kernel);
      else snprintf(text, sizeof(text), "NVIDIA's driver refused kernel %s (%d)", kLayers[i].kernel, result);
      return why = text, false;
    }
  }
  QueryPerformanceCounter(&end);
  g_kernels = kernels;  // the ones of a device the game dropped stay: its last commands may still use them
  g_device = device;
  g_increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  if (g_log != nullptr)
    g_log("tensor cores ready: kernels made in %.1f ms", static_cast<double>(end.QuadPart - begin.QuadPart) * 1e3 / static_cast<double>(frequency.QuadPart));
  return true;
}

// ---- XeFG's command list ----
// What XeFG set on the list since Execute began, as far as a kernel needs it. One list at a time: HSF calls XeFG from one thread.
struct Recording {
  uint8_t layer = 0;
  ID3D12DescriptorHeap* heap = nullptr;
  D3D12_GPU_DESCRIPTOR_HANDLE tables[2]{};
  uint32_t table_mask = 0;
  uint32_t constants[12]{};
  uint32_t constant_mask = 0;
};
Recording g_recording;
Table g_list_table;

constexpr int kDispatch = 14, kSetPipelineState = 25, kSetDescriptorHeaps = 28, kSetComputeRootSignature = 29, kSetComputeRootDescriptorTable = 31,
              kSetComputeRoot32BitConstant = 33, kSetComputeRoot32BitConstants = 35;
template <class... Arguments>
void Real(int slot, ID3D12GraphicsCommandList* list, Arguments... arguments) {
  reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, Arguments...)>(g_list_table.real[slot])(list, arguments...);
}

void STDMETHODCALLTYPE OnSetPipelineState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* state) {
  {
    std::lock_guard guard(g_lock);
    const auto found = g_layers.find(state);
    g_recording.layer = found == g_layers.end() ? uint8_t{0} : found->second;
  }
  Real(kSetPipelineState, self, state);
}
void STDMETHODCALLTYPE OnSetDescriptorHeaps(ID3D12GraphicsCommandList* self, UINT count, ID3D12DescriptorHeap* const* heaps) {
  g_recording.heap = nullptr;
  for (UINT i = 0; heaps != nullptr && i < count; ++i)
    if (heaps[i] != nullptr && heaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) g_recording.heap = heaps[i];
  Real(kSetDescriptorHeaps, self, count, heaps);
}
void STDMETHODCALLTYPE OnSetComputeRootSignature(ID3D12GraphicsCommandList* self, ID3D12RootSignature* signature) {
  g_recording.table_mask = g_recording.constant_mask = 0;
  Real(kSetComputeRootSignature, self, signature);
}
void STDMETHODCALLTYPE OnSetComputeRootDescriptorTable(ID3D12GraphicsCommandList* self, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) {
  if (index < 2) {
    g_recording.tables[index] = table;
    g_recording.table_mask |= 1u << index;
  }
  Real(kSetComputeRootDescriptorTable, self, index, table);
}
void STDMETHODCALLTYPE OnSetComputeRoot32BitConstant(ID3D12GraphicsCommandList* self, UINT index, UINT value, UINT offset) {
  if (index == 2 && offset < 12) {
    g_recording.constants[offset] = value;
    g_recording.constant_mask |= 1u << offset;
  }
  Real(kSetComputeRoot32BitConstant, self, index, value, offset);
}
void STDMETHODCALLTYPE OnSetComputeRoot32BitConstants(ID3D12GraphicsCommandList* self, UINT index, UINT count, const void* values, UINT offset) {
  if (index == 2 && values != nullptr && count != 0 && offset < 12 && count <= 12 - offset) {
    std::memcpy(g_recording.constants + offset, values, count * sizeof(uint32_t));
    g_recording.constant_mask |= ((1u << count) - 1) << offset;
  }
  Real(kSetComputeRoot32BitConstants, self, index, count, values, offset);
}

// The layer's Dispatch as a kernel on the same descriptors. False: XeFG's Dispatch runs instead.
bool Launch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z) {
  const Recording& r = g_recording;
  const Layer& layer = kLayers[r.layer - 1];
  if (z != layer.groups_z || x == 0 || y == 0 || r.table_mask != 3 || r.heap == nullptr || (r.constant_mask & layer.constants) != layer.constants) return false;
  const auto heap = r.heap->GetDesc();
  if ((heap.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) return false;
  const uint64_t gpu = r.heap->GetGPUDescriptorHandleForHeapStart().ptr;
  const size_t cpu = r.heap->GetCPUDescriptorHandleForHeapStart().ptr;
  bool fault = false;
  const auto object = [&](int table, uint32_t place, int type, uint64_t& handle) {
    const uint64_t start = r.tables[table].ptr;
    if (g_increment == 0 || start < gpu || (start - gpu) % g_increment != 0) return false;
    const uint64_t index = (start - gpu) / g_increment + place;
    if (index >= heap.NumDescriptors) return false;
    DescriptorObject request{sizeof(DescriptorObject), 0, g_device, type, {static_cast<SIZE_T>(cpu + index * g_increment)}, 0};
    const int result = Object(&request);
    fault = fault || result == kFault;
    handle = request.handle;
    return result == 0 && handle != 0;
  };
  XefgCudaParams params{};
  const uint32_t output = layer.family == Family::flow ? 1 : 2;
  if (!object(0, 0, kTexture, params.input) || (layer.family == Family::decoder && !object(0, 1, kTexture, params.skip)) || !object(0, output, kSurface, params.output) ||
      !object(1, 0, kTexture, params.weights) || !object(1, 1, kTexture, params.scale) || !object(1, 2, kTexture, params.bias)) {
    Off(fault ? "NVIDIA's driver crashed while it read a descriptor" : "NVIDIA's driver refused a descriptor");
    return false;
  }
  params.limitW = x * layer.group_width;
  params.limitH = y * layer.group_height;
  std::memcpy(params.constants, r.constants, sizeof(params.constants));
  const int result = LaunchKernel(list, g_kernels[r.layer - 1], (params.limitW + layer.tile_width - 1) / layer.tile_width,
                                  (params.limitH + layer.tile_height - 1) / layer.tile_height, layer.grid_z, params);
  if (result == 0) return true;
  Off(result == kFault ? "NVIDIA's driver crashed while it started a kernel" : "NVIDIA's driver refused to start a kernel (" + std::to_string(result) + ")");
  return false;
}
void STDMETHODCALLTYPE OnDispatch(ID3D12GraphicsCommandList* self, UINT x, UINT y, UINT z) {
  if (g_recording.layer != 0) {
    if (g_state.load(std::memory_order_relaxed) == Status::State::on && Launch(self, x, y, z)) {
      g_launches.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    g_fallbacks.fetch_add(1, std::memory_order_relaxed);
  }
  Real(kDispatch, self, x, y, z);
}

// Decides once, at the first generated frame, and makes the kernels again when the game changed its device.
bool Ready(ID3D12Device* device, ID3D12GraphicsCommandList* list) {
  const auto state = g_state.load(std::memory_order_relaxed);
  if (state == Status::State::off) return false;
  if (state == Status::State::on && device == g_device) return true;
  {
    std::lock_guard guard(g_lock);
    if (g_layers.empty()) return false;  // Intel's own 2x model, or a context from before
  }
  std::string owner;
  if (!IsKnown(list, 8, owner)) return Off("the command list belongs to another tool (" + owner + ")"), false;
  std::string why;
  if (!MakeKernels(device, why)) return Off(why), false;
  g_state.store(Status::State::on, std::memory_order_relaxed);
  return true;
}

}  // namespace

void Configure(Mode mode, LogFunction log) {
  g_configured = true;
  g_mode = mode;
  g_log = log;
}

void SetMode(Mode mode) {
  if (g_mode.exchange(mode) == mode || g_log == nullptr) return;
  g_log("XEMFG RUNS ON: %s", mode == TENSOR ? "the tensor cores" : "shaders");
}

void NoteTime(uint32_t tag, uint64_t nanoseconds) {
  if (!g_choice.Add(tag, nanoseconds)) return;
  g_milliseconds[0] = static_cast<float>(g_choice.Milliseconds(false));
  g_milliseconds[1] = static_cast<float>(g_choice.Milliseconds(true));
  if (g_log != nullptr)
    g_log("measured on this card at %ux%u, %ux: a generated frame takes %.2f ms on the tensor cores and %.2f ms on shaders. The tensor cores stay on%s", g_choice.Width(), g_choice.Height(),
          g_choice.Frames() + 1, g_choice.Milliseconds(true), g_choice.Milliseconds(false), g_choice.ShadersFaster() ? "; the menu says that shaders might be faster" : "");
}

InitScope::InitScope(ID3D12Device* device) {
  if (!g_configured || device == nullptr || g_state.load() == Status::State::off) return;
  if (std::string owner; !IsKnown(device, 7, owner)) {
    Off("the Direct3D device belongs to another tool (" + owner + ")");
    return;
  }
  {
    std::lock_guard guard(g_table_mutex);
    if (!g_device_table.Take(device, 44)) return;
    g_device_table.copy[kCreateComputePipelineState] = reinterpret_cast<void*>(&OnCreateCompute);
    g_device_table.Put(device);
  }
  device_ = device;
}
InitScope::~InitScope() {
  if (device_ != nullptr) {
    std::lock_guard guard(g_table_mutex);
    g_device_table.Remove(device_);
  }
}

ExecuteScope::ExecuteScope(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Frame& frame) {
  // One mode for all of a real frame's generated ones.
  static int mode = SHADERS;
  if (frame.index == 0) {
    const int before = mode;
    mode = g_mode.load(std::memory_order_relaxed);
    if (mode == TENSOR && before != TENSOR) g_choice.Restart();
  }
  if (!g_configured || mode == SHADERS || !Ready(device, list)) return;
  if (frame.index == 0) g_choice.NextFrame(frame.width, frame.height, frame.count);
  g_shaders_faster.store(g_choice.ShadersFaster(), std::memory_order_relaxed);
  g_decided.store(g_choice.Decided(), std::memory_order_relaxed);
  tag_ = g_choice.Tag(frame.index == 0);
  if (!g_choice.Tensor()) return;  // one of the test's shader frames
  {
    std::lock_guard guard(g_table_mutex);
    if (!g_list_table.Take(list, 60)) return;
    g_recording = {};
    auto& table = g_list_table.copy;
    table[kDispatch] = reinterpret_cast<void*>(&OnDispatch);
    table[kSetPipelineState] = reinterpret_cast<void*>(&OnSetPipelineState);
    table[kSetDescriptorHeaps] = reinterpret_cast<void*>(&OnSetDescriptorHeaps);
    table[kSetComputeRootSignature] = reinterpret_cast<void*>(&OnSetComputeRootSignature);
    table[kSetComputeRootDescriptorTable] = reinterpret_cast<void*>(&OnSetComputeRootDescriptorTable);
    table[kSetComputeRoot32BitConstant] = reinterpret_cast<void*>(&OnSetComputeRoot32BitConstant);
    table[kSetComputeRoot32BitConstants] = reinterpret_cast<void*>(&OnSetComputeRoot32BitConstants);
    g_list_table.Put(list);
  }
  list_ = list;
}
ExecuteScope::~ExecuteScope() {
  if (list_ != nullptr) {
    std::lock_guard guard(g_table_mutex);
    g_list_table.Remove(list_);
  }
}

Status Snapshot() {
  Status status;
  status.state = g_state.load();
  status.mode = static_cast<Mode>(g_mode.load());
  status.decided = g_decided.load();
  status.shaders_faster = g_shaders_faster.load();
  for (int i = 0; i < 2; ++i) status.milliseconds[i] = g_milliseconds[i].load();
  status.launches = g_launches.load(std::memory_order_relaxed);
  status.fallbacks = g_fallbacks.load(std::memory_order_relaxed);
  std::lock_guard guard(g_lock);
  strncpy_s(status.why, g_why.c_str(), _TRUNCATE);
  return status;
}

}  // namespace hsf::xmx::tensor
