// ANR as an engine (anr.cpp) on a stand-in for its DLL (fake_anr.cpp): finding its files, set-up in the background, a new size, refused frames, a crash inside it, and
// HSF.ini's FgEngine. No ANR files are needed. Run: anr_test
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdio>
#include <filesystem>
#include <map>
#include <string>

#include "../src/anr.h"
#include "../src/anr_files.h"
#include "../src/xmx.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
namespace {
int g_failures = 0;
void Check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
struct Block : hsf::ngx::Parameter {
  std::map<std::string, unsigned> uints;
  ID3D12Resource* output = nullptr;
  void Set(const char*, unsigned long long) override {}
  void Set(const char*, float) override {}
  void Set(const char*, double) override {}
  void Set(const char* name, unsigned int value) override { uints[name] = value; }
  void Set(const char*, int) override {}
  void Set(const char*, ID3D11Resource*) override {}
  void Set(const char*, ID3D12Resource*) override {}
  void Set(const char*, void*) override {}
  int Get(const char*, unsigned long long*) const override { return 0; }
  int Get(const char*, float*) const override { return 0; }
  int Get(const char*, double*) const override { return 0; }
  int Get(const char* name, unsigned int* value) const override {
    const auto it = uints.find(name);
    if (it == uints.end()) return 0;
    *value = it->second;
    return 1;
  }
  int Get(const char*, int*) const override { return 0; }
  int Get(const char*, ID3D11Resource**) const override { return 0; }
  int Get(const char* name, ID3D12Resource** value) const override {
    if (std::string(name) != "DLSSG.OutputInterpolated") return 0;
    *value = output;
    return 1;
  }
  int Get(const char*, void**) const override { return 0; }
  void Reset() override {}
};
bool Within(DWORD ms, auto condition) {
  for (const ULONGLONG end = GetTickCount64() + ms; GetTickCount64() < end; Sleep(5))
    if (condition()) return true;
  return condition();
}
}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  const fs::path here = fs::path(self).parent_path();
  const fs::path game = fs::temp_directory_path() / (L"hsf_anr_test_" + std::to_wstring(GetCurrentProcessId()));
  const fs::path deep = game / L"HSF_anr" / L"game" / L"OptiScaler" / L"custom" / L"Apex Neural Rendering FG" / L"dlssg";

  const std::wstring ini = (game / L"HSF.ini").wstring();
  fs::create_directories(game);
  const auto engine = [&](const wchar_t* value) {
    WritePrivateProfileStringW(L"HSF", L"FgEngine", value, ini.c_str());
    return hsf::xmx::EngineFromIni(ini.c_str());
  };
  Check(engine(L"anr") == hsf::xmx::ENGINE_ANR && engine(L"XeMFG") == hsf::xmx::ENGINE_XEMFG && engine(L"dlssg") == hsf::xmx::ENGINE_DLSSG && engine(L"what") == hsf::xmx::ENGINE_DLSSG && engine(nullptr) == hsf::xmx::ENGINE_DLSSG,
        "FgEngine is read, anything unknown is DLSS-G");

  hsf::anr::Configure(game.c_str(), [](const char* text) { printf("     %s\n", text); });
  Check(hsf::anr::Find(game.wstring()).empty() && !hsf::anr::Preflight(), "no HSF_anr folder: not there");
  fs::create_directories(deep);
  fs::copy_file(here / L"fake_anr" / L"nvngx_dlssg.dll", deep / L"nvngx_dlssg.dll");
  Check(hsf::anr::Find(game.wstring()).empty(), "a lone nvngx_dlssg.dll is not ANR");
  fs::create_directories(deep / L"programs");
  Check(hsf::anr::Find(game.wstring()) == (deep / L"nvngx_dlssg.dll").wstring(), "found where ANR's own zip has it");

  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Resource> small_one, large;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return printf("no D3D12 device\n"), 1;
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
  device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
  const auto texture = [&](UINT size, ComPtr<ID3D12Resource>& out) {
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R10G10B10A2_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
  };
  texture(64, small_one);
  texture(128, large);
  Block params;
  params.output = small_one.Get();
  params.uints["DLSSG.Reset"] = 0;

  Check(!hsf::anr::Ready(list.Get(), &params), "the first frame starts the set-up and is not ANR's");
  Check(Within(10000, [&] { return hsf::anr::Ready(list.Get(), &params); }), "ready a moment later");
  const HMODULE fake = GetModuleHandleW((deep / L"nvngx_dlssg.dll").c_str());
  const auto answer = reinterpret_cast<void (*)(int)>(GetProcAddress(fake, "FakeAnswer"));
  const auto count = reinterpret_cast<int (*)(int)>(GetProcAddress(fake, "FakeCount"));
  if (answer == nullptr || count == nullptr) return printf("FAIL the stand-in did not load\n"), 1;
  Check(hsf::anr::Snapshot().max_frames == 4, "how many frames it makes is asked");
  const int blank = count(3);
  Check(count(2) == 2 && blank == 1, "two blank frames of HSF's own first");
  Check(hsf::anr::Evaluate(list.Get(), &params, true) && count(3) == blank + 1 && params.uints["DLSSG.Reset"] == 0, "after another engine's turn it starts over, and DLSS-G's own Reset is put back");
  Check(hsf::anr::Evaluate(list.Get(), &params, false) && count(3) == blank + 1, "then it goes on");

  ComPtr<ID3D12CommandAllocator> compute_allocator;
  ComPtr<ID3D12GraphicsCommandList> compute;
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&compute_allocator));
  device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, compute_allocator.Get(), nullptr, IID_PPV_ARGS(&compute));
  Check(hsf::anr::Ready(compute.Get(), &params) && hsf::anr::Ready(list.Get(), &params), "DLSS-G on another queue: no new set-up");
  params.output = large.Get();
  Check(!hsf::anr::Ready(list.Get(), &params) && !hsf::anr::Evaluate(list.Get(), &params, false), "a new size: not ANR's until it is set up again");
  Check(Within(10000, [&] { return hsf::anr::Ready(list.Get(), &params); }) && count(0) == 2 && count(1) == 1, "set up again, and the old one let go");

  answer(static_cast<int>(0xBAD00000));
  hsf::anr::Evaluate(list.Get(), &params, false);
  answer(1);
  hsf::anr::Evaluate(list.Get(), &params, false);
  Check(!hsf::anr::Snapshot().failed, "one refused frame is let pass");
  answer(static_cast<int>(0xBAD00000));
  for (int i = 0; i < 3; ++i) hsf::anr::Evaluate(list.Get(), &params, false);
  Check(hsf::anr::Snapshot().failed && !hsf::anr::Ready(list.Get(), &params), "three in a row end it");
  answer(1);
  hsf::anr::TryAgain();
  hsf::anr::Ready(list.Get(), &params);
  Check(Within(10000, [&] { return hsf::anr::Ready(list.Get(), &params); }) && hsf::anr::Evaluate(list.Get(), &params, false), "picked again, it works again");
  answer(0);
  Check(!hsf::anr::Evaluate(list.Get(), &params, false) && hsf::anr::Snapshot().failed, "a crash inside it does not take the game down");

  printf("%d failed\n", g_failures);
  FreeLibrary(fake);
  std::error_code ignored;
  fs::remove_all(game, ignored);
  return g_failures == 0 ? 0 : 1;
}
