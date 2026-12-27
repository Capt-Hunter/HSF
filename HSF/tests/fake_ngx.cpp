// A stand-in for the driver's _nvngx.dll, for xmx_live_test: makes handles and counts calls. EvaluateFeature_C goes through the exported EvaluateFeature, as a driver or a tool may.
#include <windows.h>

namespace {
volatile LONG g_calls = 0;
volatile LONG_PTR g_next = 0x10000;
}  // namespace

extern "C" __declspec(dllexport) __declspec(noinline) int __cdecl NVSDK_NGX_D3D12_CreateFeature(void*, int, const void*, void** handle) {
  *handle = reinterpret_cast<void*>(InterlockedAdd64(&g_next, 0x100));
  return 1;
}
extern "C" __declspec(dllexport) __declspec(noinline) int __cdecl NVSDK_NGX_D3D12_EvaluateFeature(void*, const void*, const void*, void*) {
  InterlockedIncrement(&g_calls);
  return 1;
}
extern "C" __declspec(dllexport) __declspec(noinline) int __cdecl NVSDK_NGX_D3D12_EvaluateFeature_C(void* list, const void* handle, const void* params, void* callback) {
  InterlockedIncrement(&g_calls);
  using Evaluate = int(__cdecl*)(void*, const void*, const void*, void*);
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&NVSDK_NGX_D3D12_CreateFeature), &self);
  return reinterpret_cast<Evaluate>(GetProcAddress(self, "NVSDK_NGX_D3D12_EvaluateFeature"))(list, handle, params, callback);
}
extern "C" __declspec(dllexport) int __cdecl FakeCalls() { return static_cast<int>(g_calls); }
