// The DLSS hook on the bench: hooks the real _nvngx.dll of this machine's driver, and takes a stand-in DLSS call on a real device, reading back what was copied.
// Nothing here renders DLSS: the real call is made once with nothing set up, only to see it comes back through the hook. Run: ngx_input_test
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "../src/ngx_input.h"

#pragma comment(lib, "advapi32.lib")  // RegGetValueW

using Microsoft::WRL::ComPtr;

namespace {
int g_failures = 0;
void Check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
void Print(const char* text) { printf("     %s\n", text); }

// The stand-in for NGX's block. Each name asked for that is set answers success, the rest fail, as NGX's does.
struct Block : hsf::ngx::Parameter {
  std::map<std::string, float> floats;
  std::map<std::string, unsigned> uints;
  std::map<std::string, ID3D12Resource*> resources;
  void Set(const char*, unsigned long long) override {}
  void Set(const char*, float) override {}
  void Set(const char*, double) override {}
  void Set(const char*, unsigned int) override {}
  void Set(const char*, int) override {}
  void Set(const char*, ID3D11Resource*) override {}
  void Set(const char*, ID3D12Resource*) override {}
  void Set(const char*, void*) override {}
  int Get(const char*, unsigned long long*) const override { return 0; }
  int Get(const char* name, float* value) const override {
    const auto it = floats.find(name);
    if (it == floats.end()) return 0;
    *value = it->second;
    return 1;
  }
  int Get(const char*, double*) const override { return 0; }
  int Get(const char* name, unsigned int* value) const override {
    const auto it = uints.find(name);
    if (it == uints.end()) return 0;
    *value = it->second;
    return 1;
  }
  int Get(const char* name, int* value) const override {
    const auto it = uints.find(name);
    if (it == uints.end()) return 0;
    *value = static_cast<int>(it->second);
    return 1;
  }
  int Get(const char*, ID3D11Resource**) const override { return 0; }
  int Get(const char* name, ID3D12Resource** value) const override {
    const auto it = resources.find(name);
    if (it == resources.end()) return 0;
    *value = it->second;
    return 1;
  }
  int Get(const char*, void**) const override { return 0; }
  void Reset() override {}
};

struct Gpu {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  UINT64 value = 0;
  void Run() {
    if (const HRESULT hr = list->Close(); FAILED(hr)) {
      printf("     Close gives 0x%08lx\n", static_cast<unsigned long>(hr));
      Check(false, "the list with HSF's work in it closes");
    }
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), ++value);
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(value, event);
    WaitForSingleObject(event, 5000);
    CloseHandle(event);
    allocator->Reset();
    list->Reset(allocator.Get(), nullptr);
  }
};

void BarrierOf(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  barrier.Transition.StateBefore = from;
  barrier.Transition.StateAfter = to;
  list->ResourceBarrier(1, &barrier);
}

ComPtr<ID3D12Resource> Buffer(ID3D12Device* device, D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
  const D3D12_HEAP_PROPERTIES heap{type};
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = bytes;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> buffer;
  device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer));
  return buffer;
}

// The first texel of a texture in the readable state.
void ReadFirst(Gpu& gpu, ID3D12Resource* texture, void* out, size_t bytes) {
  const D3D12_RESOURCE_DESC desc = texture->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
  UINT64 total = 0;
  gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
  ComPtr<ID3D12Resource> readback = Buffer(gpu.device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
  const D3D12_RESOURCE_STATES readable = hsf::ngx::COPY_STATE;
  BarrierOf(gpu.list.Get(), texture, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION to{}, from{};
  to.pResource = readback.Get();
  to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  to.PlacedFootprint = footprint;
  from.pResource = texture;
  from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  BarrierOf(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
  gpu.Run();
  void* mapped = nullptr;
  readback->Map(0, nullptr, &mapped);
  std::memcpy(out, mapped, bytes);
  readback->Unmap(0, nullptr);
}

// DLSS calls on async compute: Direct3D refuses a whole compute list for one barrier with PIXEL_SHADER_RESOURCE in it. Close failed, the game lost all it had
// recorded there (its geometry fell apart), and with the conversion shader NVIDIA's driver crashed. Each depth format takes its own way, so each is tried.
void TestComputeList(Gpu& direct, ID3D12Resource* motion, ID3D12Resource* depth, float value, const char* name) {
  Gpu compute;
  compute.device = direct.device;
  const D3D12_COMMAND_QUEUE_DESC queue{D3D12_COMMAND_LIST_TYPE_COMPUTE};
  compute.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&compute.queue));
  compute.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&compute.allocator));
  compute.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, compute.allocator.Get(), nullptr, IID_PPV_ARGS(&compute.list));
  compute.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&compute.fence));
  Block block;
  block.resources["MotionVectors"] = motion;
  block.resources["Depth"] = depth;
  block.uints["DLSS.Feature.Create.Flags"] = (1 << 1) | (1 << 3);
  block.uints["DLSS.Render.Subrect.Dimensions.Width"] = 640;
  block.uints["DLSS.Render.Subrect.Dimensions.Height"] = 360;
  for (int i = 0; i < 3; ++i) {
    // As in the game: some calls on the direct queue, then compute ones on the same copies.
    Gpu& on = i == 0 ? direct : compute;
    hsf::ngx::Frame before, frame;
    hsf::ngx::Latest(&before);
    hsf::ngx::Capture(on.list.Get(), &block);
    on.Run();
    float read = -1.f;
    const bool taken = hsf::ngx::Latest(&frame) && frame.serial > before.serial;
    if (taken) ReadFirst(direct, frame.depth, &read, sizeof(read));
    char what[120];
    snprintf(what, sizeof(what), "%s depth, call on a %s list: taken, and the depth is right (%.3f)", name, i == 0 ? "direct" : "compute", read);
    Check(taken && std::fabs(read - value) < 1e-4f, what);
  }
}

// Counts what is set on one command list, through a method table of its own.
struct HeapWatch {
  static constexpr int SET_PIPELINE = 25, SET_HEAPS = 28, SET_ROOT = 29;
  static inline void* table[60];
  static inline void** real = nullptr;
  static inline int calls = 0;
  static void STDMETHODCALLTYPE OnPipeline(ID3D12GraphicsCommandList* self, ID3D12PipelineState* state) {
    ++calls;
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*)>(real[SET_PIPELINE])(self, state);
  }
  static void STDMETHODCALLTYPE OnHeaps(ID3D12GraphicsCommandList* self, UINT count, ID3D12DescriptorHeap* const* heaps) {
    ++calls;
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*)>(real[SET_HEAPS])(self, count, heaps);
  }
  static void STDMETHODCALLTYPE OnRoot(ID3D12GraphicsCommandList* self, ID3D12RootSignature* root) {
    ++calls;
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*)>(real[SET_ROOT])(self, root);
  }
  ID3D12GraphicsCommandList* list;
  explicit HeapWatch(ID3D12GraphicsCommandList* on) : list(on) {
    real = *reinterpret_cast<void***>(list);
    std::memcpy(table, real, sizeof(table));
    table[SET_PIPELINE] = reinterpret_cast<void*>(&OnPipeline);
    table[SET_HEAPS] = reinterpret_cast<void*>(&OnHeaps);
    table[SET_ROOT] = reinterpret_cast<void*>(&OnRoot);
    calls = 0;
    *reinterpret_cast<void***>(list) = table;
  }
  ~HeapWatch() { *reinterpret_cast<void***>(list) = real; }
};

bool Near(float a, float b) { return std::fabs(a - b) < 1e-5f; }
// Two sources of DLSS calls whose lists do not come from one device object, taking turns, as in a game where some of the calls come on ReShade's wrapped lists and
// some on the driver's own (seen with ReShade 6.8: HSF's descriptor heap, made on the one, crashed the driver on the other). WARP stands in for the second device.
void TestTwoDevices() {
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter> warp;
  CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
  if (factory == nullptr || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
    Check(false, "two devices: WARP is there");
    return;
  }
  struct Side {
    Gpu gpu;
    ComPtr<ID3D12Resource> motion, depth;
    ComPtr<ID3D12DescriptorHeap> dsv;
    float value;
  } sides[2];
  sides[0].value = 0.25f;
  sides[1].value = 0.5f;
  for (int i = 0; i < 2; ++i) {
    Side& s = sides[i];
    Gpu& g = s.gpu;
    Check(SUCCEEDED(D3D12CreateDevice(i == 0 ? nullptr : warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device))), "two devices: device");
    if (g.device == nullptr) return;
    const D3D12_COMMAND_QUEUE_DESC queue{D3D12_COMMAND_LIST_TYPE_DIRECT};
    g.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&g.queue));
    g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator));
    g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator.Get(), nullptr, IID_PPV_ARGS(&g.list));
    g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 2288;
    desc.Height = 960;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&s.motion));
    desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    clear.DepthStencil.Depth = s.value;
    g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&s.depth));
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    g.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&s.dsv));
    D3D12_DEPTH_STENCIL_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g.device->CreateDepthStencilView(s.depth.Get(), &view, s.dsv->GetCPUDescriptorHandleForHeapStart());
    g.list->ClearDepthStencilView(s.dsv->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, s.value, 0, 0, nullptr);
    BarrierOf(g.list.Get(), s.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.Run();
  }
  ID3D12Resource* first_copy[2] = {};
  bool same_copy = true;
  for (int round = 0; round < 6; ++round) {
    Side& s = sides[round % 2];
    Block block;
    block.resources["MotionVectors"] = s.motion.Get();
    block.resources["Depth"] = s.depth.Get();
    block.uints["DLSS.Feature.Create.Flags"] = (1 << 1) | (1 << 3);
    block.uints["DLSS.Render.Subrect.Dimensions.Width"] = 2288;
    block.uints["DLSS.Render.Subrect.Dimensions.Height"] = 960;
    hsf::ngx::Frame before, frame;
    hsf::ngx::Latest(&before);
    hsf::ngx::Capture(s.gpu.list.Get(), &block);
    s.gpu.Run();
    char what[120];
    snprintf(what, sizeof(what), "two devices, call %d: taken", round);
    const bool taken = hsf::ngx::Latest(&frame) && frame.serial > before.serial;
    Check(taken, what);
    ComPtr<ID3D12Device> made_on;
    if (taken) frame.depth->GetDevice(IID_PPV_ARGS(&made_on));
    snprintf(what, sizeof(what), "two devices, call %d: the copy is from the list's own device", round);
    Check(made_on != nullptr && made_on == s.gpu.device, what);
    if (made_on != s.gpu.device) return;
    float depth = 0.f;
    ReadFirst(s.gpu, frame.depth, &depth, sizeof(depth));
    snprintf(what, sizeof(what), "two devices, call %d: its depth comes through (%.2f)", round, depth);
    Check(Near(depth, s.value), what);
    if (first_copy[round % 2] == nullptr) first_copy[round % 2] = frame.depth;
    same_copy = same_copy && first_copy[round % 2] == frame.depth;
  }
  Check(same_copy, "two devices: each keeps its copies, nothing is made again on a change of turns");
}
}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);  // the last line is still seen when a call takes the process down
  hsf::ngx::Start(&Print);

  // 1. The real DLL of this driver: does the hook accept how its calls start, and does a call come back through it?
  wchar_t system[MAX_PATH] = L"";
  GetSystemDirectoryW(system, MAX_PATH);
  HMODULE ngx = LoadLibraryW(L"_nvngx.dll");
  if (ngx == nullptr) {
    // Where the driver says its NGX core is, as NGX itself finds it. The driver's folder name changes between drivers (nv_dispi.inf on older
    // ones, nvaei.inf on 621), so the folder search below is only the fallback.
    wchar_t folder[MAX_PATH] = L"";
    DWORD size = sizeof(folder);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ, nullptr, folder, &size) == ERROR_SUCCESS)
      ngx = LoadLibraryW((std::wstring(folder) + L"\\_nvngx.dll").c_str());
  }
  if (ngx == nullptr) {
    WIN32_FIND_DATAW found;
    const std::wstring store = std::wstring(system) + L"\\DriverStore\\FileRepository\\nv*.inf_amd64_*";
    const HANDLE search = FindFirstFileW(store.c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
      do {
        const std::wstring path = std::wstring(system) + L"\\DriverStore\\FileRepository\\" + found.cFileName + L"\\_nvngx.dll";
        ngx = LoadLibraryW(path.c_str());
      } while (ngx == nullptr && FindNextFileW(search, &found));
      FindClose(search);
    }
  }
  Check(ngx != nullptr, "this driver's _nvngx.dll loads");
  hsf::ngx::Poll();
  Check(hsf::ngx::HookedCalls() >= 2, "the DLSS calls of the real DLL are hooked");
  if (ngx != nullptr) {
    using Evaluate = int(__cdecl*)(void*, const void*, const void*, void*);
    const auto evaluate = reinterpret_cast<Evaluate>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    if (evaluate != nullptr) {
      const int result = evaluate(nullptr, nullptr, nullptr, nullptr);
      printf("     the real call with nothing set up says 0x%08x\n", result);
      Check(result != 1, "the real call runs through the hook and refuses, with no capture");
    }
  }

  // 2. A stand-in call, with depth that has stencil as Unreal's has.
  Gpu gpu;
  ComPtr<ID3D12Debug> debug;
  if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
  Check(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device))), "device");
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  gpu.device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&gpu.queue));
  gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator));
  gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&gpu.list));
  gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence));

  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC tex{};
  tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tex.Width = 800;
  tex.Height = 450;
  tex.DepthOrArraySize = 1;
  tex.MipLevels = 1;
  tex.SampleDesc.Count = 1;
  tex.Format = DXGI_FORMAT_R16G16_FLOAT;
  tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  const float motion_value[4] = {0.5f, -0.25f, 0, 0};
  D3D12_CLEAR_VALUE motion_clear{};
  motion_clear.Format = tex.Format;
  std::memcpy(motion_clear.Color, motion_value, sizeof(motion_value));
  ComPtr<ID3D12Resource> motion, depth;
  Check(SUCCEEDED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_RENDER_TARGET, &motion_clear, IID_PPV_ARGS(&motion))), "game's vectors");
  tex.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
  tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_CLEAR_VALUE depth_clear{};
  depth_clear.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  depth_clear.DepthStencil.Depth = 0.75f;
  Check(SUCCEEDED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, IID_PPV_ARGS(&depth))), "game's depth, with stencil");

  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
  rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  rtv_heap_desc.NumDescriptors = 1;
  D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc{};
  dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  dsv_heap_desc.NumDescriptors = 1;
  ComPtr<ID3D12DescriptorHeap> rtv_heap, dsv_heap;
  gpu.device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap));
  gpu.device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&dsv_heap));
  gpu.device->CreateRenderTargetView(motion.Get(), nullptr, rtv_heap->GetCPUDescriptorHandleForHeapStart());
  D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
  dsv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  gpu.device->CreateDepthStencilView(depth.Get(), &dsv, dsv_heap->GetCPUDescriptorHandleForHeapStart());
  gpu.list->ClearRenderTargetView(rtv_heap->GetCPUDescriptorHandleForHeapStart(), motion_value, 0, nullptr);
  gpu.list->ClearDepthStencilView(dsv_heap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 0, nullptr);
  BarrierOf(gpu.list.Get(), motion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  BarrierOf(gpu.list.Get(), depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

  Block block;
  block.resources["MotionVectors"] = motion.Get();
  block.resources["Depth"] = depth.Get();
  block.floats["MV.Scale.X"] = 640.f;
  block.floats["MV.Scale.Y"] = -360.f;
  block.floats["Jitter.Offset.X"] = 0.25f;
  block.floats["Jitter.Offset.Y"] = -0.125f;
  block.uints["DLSS.Feature.Create.Flags"] = (1 << 1) | (1 << 3);  // low-resolution vectors, reversed depth
  block.uints["DLSS.Render.Subrect.Dimensions.Width"] = 640;
  block.uints["DLSS.Render.Subrect.Dimensions.Height"] = 360;
  block.uints["Reset"] = 1;

  hsf::ngx::Frame frame;
  Check(!hsf::ngx::Latest(&frame), "nothing before the first call");
  {
    // A game crashed in the driver on the descriptor table HSF set there.
    HeapWatch watch(gpu.list.Get());
    hsf::ngx::Capture(gpu.list.Get(), &block);
    Check(HeapWatch::calls == 0, "depth with stencil: no descriptor heap, root signature or pipeline set on the game's list");
  }
  gpu.Run();
  Check(hsf::ngx::Latest(&frame), "the call is taken");
  Check(frame.width == 640 && frame.height == 360, "the part in use is the render size, not the texture");
  Check(Near(frame.scale[0], 1.f) && Near(frame.scale[1], -1.f), "scale: NGX's over the render size");
  Check(Near(frame.jitter[0], 0.25f) && Near(frame.jitter[1], -0.125f), "jitter");
  Check(frame.depth_inverted && !frame.jittered && !frame.full_res, "flags read");
  Check(frame.reset, "reset read");
  if (frame.motion != nullptr && frame.depth != nullptr) {
    // R16G16_FLOAT: 0.5 and -0.25 as 16-bit floats.
    uint16_t read_motion[2] = {};
    ReadFirst(gpu, frame.motion, read_motion, sizeof(read_motion));
    printf("     copied vectors %04x %04x\n", read_motion[0], read_motion[1]);
    Check(read_motion[0] == 0x3800 && read_motion[1] == 0xB400, "the vectors are copied");
    float read_depth = 0.f;
    ReadFirst(gpu, frame.depth, &read_depth, sizeof(read_depth));
    printf("     copied depth %.3f\n", read_depth);
    Check(Near(read_depth, 0.75f), "depth is copied out from beside its stencil");
    Check(frame.depth->GetDesc().Format == DXGI_FORMAT_R32_FLOAT, "depth is R32_FLOAT");
    Check(frame.motion->GetDesc().Width == frame.depth->GetDesc().Width, "both copies are one size");
  }

  TestComputeList(gpu, motion.Get(), depth.Get(), 0.75f, "D32 with stencil");
  hsf::ngx::Latest(&frame);

  // A small call after the main one, as for a mirror, must not take over.
  block.uints["DLSS.Render.Subrect.Dimensions.Width"] = 100;
  block.uints["DLSS.Render.Subrect.Dimensions.Height"] = 100;
  const uint64_t before = frame.serial;
  hsf::ngx::Capture(gpu.list.Get(), &block);
  gpu.Run();
  hsf::ngx::Latest(&frame);
  Check(frame.serial == before && frame.width == 640, "a small second call does not take over");

  // DLAA to Quality: every call from now on is less than half the area of the largest. After 240 of them the largest is forgotten and the new
  // size is taken (Gothic Remake: HSF fell back to flow for good, as its clock counted taken calls only and stopped).
  block.uints["DLSS.Render.Subrect.Dimensions.Width"] = 300;
  block.uints["DLSS.Render.Subrect.Dimensions.Height"] = 200;
  for (int i = 0; i < 200; ++i) hsf::ngx::Capture(gpu.list.Get(), &block);
  gpu.Run();
  hsf::ngx::Latest(&frame);
  Check(frame.serial == before, "a smaller size is refused for a while");
  for (int i = 0; i < 50; ++i) hsf::ngx::Capture(gpu.list.Get(), &block);
  gpu.Run();
  hsf::ngx::Latest(&frame);
  Check(frame.serial > before && frame.width == 300, "after 240 calls of a smaller size (DLAA to Quality), it is taken");

  // D24 and D16 depth cannot be copied to R32_FLOAT: a shader converts them, and the values come through.
  struct UnormCase {
    DXGI_FORMAT resource, view;
    float value, tolerance;
    const char* name;
  };
  const UnormCase unorm_cases[] = {{DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, 0.5f, 1e-5f, "D24"},
                                   {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, 0.25f, 1e-4f, "D16"}};
  block.uints["DLSS.Render.Subrect.Dimensions.Width"] = 640;
  block.uints["DLSS.Render.Subrect.Dimensions.Height"] = 360;
  uint64_t last = frame.serial;
  for (const UnormCase& u : unorm_cases) {
    tex.Format = u.resource;
    ComPtr<ID3D12Resource> unorm;
    D3D12_CLEAR_VALUE unorm_clear{};
    unorm_clear.Format = u.view;
    unorm_clear.DepthStencil.Depth = u.value;
    char what[160];
    snprintf(what, sizeof(what), "game's %s depth", u.name);
    Check(SUCCEEDED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_DEPTH_WRITE, &unorm_clear, IID_PPV_ARGS(&unorm))), what);
    if (unorm == nullptr) continue;
    D3D12_DEPTH_STENCIL_VIEW_DESC unorm_dsv{};
    unorm_dsv.Format = u.view;
    unorm_dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device->CreateDepthStencilView(unorm.Get(), &unorm_dsv, dsv_heap->GetCPUDescriptorHandleForHeapStart());
    gpu.list->ClearDepthStencilView(dsv_heap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, u.value, 0, 0, nullptr);
    BarrierOf(gpu.list.Get(), unorm.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    block.resources["Depth"] = unorm.Get();
    hsf::ngx::Capture(gpu.list.Get(), &block);
    gpu.Run();
    hsf::ngx::Latest(&frame);
    snprintf(what, sizeof(what), "%s depth is taken", u.name);
    Check(frame.serial > last, what);
    last = frame.serial;
    if (frame.depth == nullptr) continue;
    snprintf(what, sizeof(what), "%s depth comes out R32_FLOAT", u.name);
    Check(frame.depth->GetDesc().Format == DXGI_FORMAT_R32_FLOAT, what);
    float read_unorm = -1.f;
    ReadFirst(gpu, frame.depth, &read_unorm, sizeof(read_unorm));
    printf("     converted %s depth %.6f\n", u.name, read_unorm);
    snprintf(what, sizeof(what), "%s depth %.2f comes through the conversion", u.name, u.value);
    Check(std::fabs(read_unorm - u.value) < u.tolerance, what);
    // A second frame on the same texture reuses the pass and still reads right.
    {
      HeapWatch watch(gpu.list.Get());
      hsf::ngx::Capture(gpu.list.Get(), &block);
      Check(HeapWatch::calls == 3, "the shader path is seen setting its heap, root signature and pipeline (the watch works)");
    }
    gpu.Run();
    hsf::ngx::Latest(&frame);
    read_unorm = -1.f;
    ReadFirst(gpu, frame.depth, &read_unorm, sizeof(read_unorm));
    snprintf(what, sizeof(what), "%s depth, second frame", u.name);
    Check(frame.serial > last && std::fabs(read_unorm - u.value) < u.tolerance, what);
    TestComputeList(gpu, motion.Get(), unorm.Get(), u.value, u.name);
    hsf::ngx::Latest(&frame);
    last = frame.serial;
  }

  // Depth in a format HSF has no way to read leaves the last good frame and no broken one.
  tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  tex.Flags = D3D12_RESOURCE_FLAG_NONE;
  ComPtr<ID3D12Resource> odd;
  gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&odd));
  block.resources["Depth"] = odd.Get();
  hsf::ngx::Capture(gpu.list.Get(), &block);
  gpu.Run();
  hsf::ngx::Latest(&frame);
  Check(frame.serial == last, "depth in a format that cannot be read is refused");

  TestTwoDevices();

  Check(gpu.device->GetDeviceRemovedReason() == S_OK, "the device is fine");
  hsf::ngx::Stop(false);
  printf(g_failures == 0 ? "all passed\n" : "%d FAILED\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
