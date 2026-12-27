// The live switch's hook on NGX (xmx.cpp RuntimeCall) on a stand-in _nvngx.dll (fake_ngx.cpp): which calls it takes for frame generation, calls inside calls, and that it keeps its
// module loaded. No game, no GPU work. Needs Intel's libxess_fg.dll and libxell.dll, which are not in the repository: put them next to this exe or in the folder given as
// its argument. Without them it says so and passes. Run: xmx_live_test [folder]
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdio>
#include <map>
#include <string>
#include <thread>

#include "../src/ngx_input.h"
#include "../src/xmx.h"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
std::string g_said;
void Print(const char* text) {
  g_said += std::string(text) + "\n";
  printf("     %s\n", text);
}
bool Said(const char* text) { return g_said.find(text) != std::string::npos; }

// NGX's parameter block. `asked` counts how often frame generation's own frame number was read: only a call the hook takes for frame generation reads it.
struct Block : hsf::ngx::Parameter {
  std::map<std::string, unsigned> uints;
  std::map<std::string, ID3D12Resource*> resources;
  mutable int asked = 0;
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
    if (std::string(name) == "DLSSG.MultiFrameIndex") ++asked;
    const auto it = uints.find(name);
    if (it == uints.end()) return 0;
    *value = it->second;
    return 1;
  }
  int Get(const char* name, int* value) const override {
    unsigned int found = 0;
    if (Get(name, &found) != 1) return 0;
    *value = static_cast<int>(found);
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

using Create = int(__cdecl*)(ID3D12GraphicsCommandList*, int, const hsf::ngx::Parameter*, void**);
using Evaluate = int(__cdecl*)(ID3D12GraphicsCommandList*, const void*, const hsf::ngx::Parameter*, void*);
constexpr int DLSS = 1, FRAME_GENERATION = 11;
}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);  // a crash keeps what was said before it
  wchar_t folder[MAX_PATH];
  GetModuleFileNameW(nullptr, folder, MAX_PATH);
  *wcsrchr(folder, L'\\') = L'\0';
  const std::wstring here = folder;
  std::wstring intel = here;
  if (argc > 1) {
    wchar_t given[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, argv[1], -1, given, MAX_PATH);
    intel = given;
  }
  const HMODULE ngx = LoadLibraryW((here + L"\\fake_ngx\\_nvngx.dll").c_str());
  Check(ngx != nullptr, "the stand-in _nvngx.dll loads");
  if (ngx == nullptr) return 1;
  // Resolved by address, as a game does: the calls go through whatever is hooked at the function's start.
  const auto create = reinterpret_cast<Create>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
  const auto evaluate = reinterpret_cast<Evaluate>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
  const auto evaluate_c = reinterpret_cast<Evaluate>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature_C"));
  const auto calls = reinterpret_cast<int(__cdecl*)()>(GetProcAddress(ngx, "FakeCalls"));
  // Never touched: with no back buffer in the block XeFG has nothing to do, and the call goes on to the stand-in.
  auto* const list = reinterpret_cast<ID3D12GraphicsCommandList*>(0x1000);
  // A real texture, as HSF's log reads its size. Nothing is drawn.
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  Microsoft::WRL::ComPtr<ID3D12Resource> made;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&made));
  Check(made != nullptr, "a small texture is made");
  if (made == nullptr) return 1;
  ID3D12Resource* const texture = made.Get();

  // One block for DLSS and frame generation, as Streamline gives them.
  Block shared;
  shared.uints["DLSSG.EnableInterp"] = 1;
  shared.resources["DLSSG.OutputInterpolated"] = texture;
  shared.resources["MotionVectors"] = texture;

  // DLSS made before anything of HSF's is in.
  void* early_dlss = nullptr;
  create(list, DLSS, &shared, &early_dlss);
  hsf::ngx::Start(&Print);
  hsf::ngx::Poll();
  Check(hsf::ngx::HookedCalls() >= 2, "the NGX readers' hooks are in");
  void* early_generation = nullptr;
  create(list, FRAME_GENERATION, &shared, &early_generation);  // seen by the readers, not by XeMFG

  hsf::xmx::SetHandleFeature(&hsf::ngx::FeatureOf);
  hsf::xmx::Configure(true, intel.c_str(), &Print);
  hsf::xmx::Poll();
  if (!Said("hooked NGX")) {
    printf("SKIPPED: Intel's libxess_fg.dll 1.3.1.78 and libxell.dll are not here\n");
    return 0;
  }

  evaluate(list, early_dlss, &shared, nullptr);  // the readers guess at its kind now
  Check(shared.asked == 0, "DLSS made before the hooks is not taken for frame generation at its first call");
  evaluate(list, early_dlss, &shared, nullptr);
  evaluate(list, early_dlss, &shared, nullptr);
  Check(shared.asked == 0, "nor at the calls after it");
  evaluate(list, early_generation, &shared, nullptr);
  Check(shared.asked > 0, "frame generation made before XeMFG's hooks is known from its CreateFeature");

  void* generation = nullptr;
  create(list, FRAME_GENERATION, &shared, &generation);
  shared.asked = 0;
  evaluate(list, generation, &shared, nullptr);
  Check(shared.asked > 0, "frame generation made with the hooks in is taken");
  void* other = nullptr;
  for (int i = 0; i < 200; ++i) create(list, DLSS, &shared, &other);
  shared.asked = 0;
  evaluate(list, generation, &shared, nullptr);
  Check(shared.asked > 0, "and still after 200 newer features");
  Check(hsf::ngx::FeatureOf(generation) == FRAME_GENERATION, "the readers still know it too");
  shared.asked = 0;
  evaluate(list, other, &shared, nullptr);
  Check(shared.asked == 0, "a new DLSS is not");

  // The stand-in's _C calls the plain function again for the same frame, on the same thread.
  const int before = calls();
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::thread nested([&] {
    evaluate_c(list, generation, &shared, nullptr);
    SetEvent(done);
  });
  const bool came_back = WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
  Check(came_back, "a call inside a call comes back");
  if (!came_back) {
    nested.detach();
    printf("%d failed\n", ++g_failures);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 1);
  }
  nested.join();
  Check(calls() == before + 2, "and reaches NVIDIA's code once for each");

  Check(hsf::xmx::SetWanted(false), "back to DLSS-G while running");
  evaluate(list, generation, &shared, nullptr);
  Check(Said("now making the frames: DLSS-G"), "DLSS-G makes the frames again");
  printf("%d failed\n", g_failures);
  fflush(stdout);
  TerminateProcess(GetCurrentProcess(), g_failures == 0 ? 0 : 1);  // Intel's DLLs and the hooks stay as they are
}
