// A stand-in for ANR's nvngx_dlssg.dll, for anr_test: the calls HSF makes, counted, with failures to order.
#include <windows.h>

#include "../src/ngx_input.h"

namespace {
volatile LONG g_made = 0, g_released = 0, g_evaluated = 0, g_resets = 0;
volatile LONG g_answer = 1;  // what EvaluateFeature gives back; 0 crashes
int g_feature = 0;
}  // namespace

extern "C" {
__declspec(dllexport) void NRFG_PresentationControl() {}
__declspec(dllexport) int NVSDK_NGX_D3D12_Init_Ext(unsigned long long, const wchar_t*, ID3D12Device*, int, const void*) { return 1; }
__declspec(dllexport) int NVSDK_NGX_D3D12_PopulateParameters_Impl(hsf::ngx::Parameter* params) {
  params->Set("DLSSG.MultiFrameCountMax", 4u);
  return 1;
}
__declspec(dllexport) int NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, int feature, hsf::ngx::Parameter* params, void** handle) {
  unsigned int width = 0;
  if (feature != 11 || params->Get("DLSSG.Width", &width) != 1 || width == 0) return static_cast<int>(0xBAD00005);
  InterlockedIncrement(&g_made);
  *handle = &g_feature;
  return 1;
}
__declspec(dllexport) int NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList*, const void* handle, const hsf::ngx::Parameter* params, void*) {
  if (handle != &g_feature) return static_cast<int>(0xBAD00005);
  if (g_answer == 0) *reinterpret_cast<volatile int*>(8) = 1;
  InterlockedIncrement(&g_evaluated);
  unsigned int reset = 0;
  if (params->Get("DLSSG.Reset", &reset) == 1 && reset != 0) InterlockedIncrement(&g_resets);
  return g_answer;
}
__declspec(dllexport) int NVSDK_NGX_D3D12_ReleaseFeature(void*) {
  InterlockedIncrement(&g_released);
  return 1;
}
__declspec(dllexport) void FakeAnswer(int answer) { g_answer = answer; }
__declspec(dllexport) int FakeCount(int what) { return static_cast<int>(what == 0 ? g_made : what == 1 ? g_released : what == 2 ? g_evaluated : g_resets); }
}
