// HSF's own shaders, compiled once per run. The passes are made again whenever the size of their input changes, and compiling them anew
// each time was a hitch of 90 to 190 ms on the game's own thread, at every switch to the flow in a game whose DLSS stops in menus.
#pragma once

#include <windows.h>

#include <d3dcompiler.h>

#include <cstddef>

namespace hsf::shaders {

struct Compiled {
  const char* source = nullptr;
  ID3DBlob* code = nullptr;  // kept until the process ends: d3dcompiler_47.dll may be gone before HSF's own clean-up
};
constexpr int MAX_COMPILED = 24;
inline Compiled g_compiled[MAX_COMPILED];
inline SRWLOCK g_compile_lock = SRWLOCK_INIT;

// Compute shader `source` (a string that stays in memory: it is known by its address), entry "main". Any thread. One that is being compiled on another thread
// is waited for. `code` gets its own reference.
inline HRESULT Compile(const char* source, size_t size, const char* name, ID3DBlob** code) {
  AcquireSRWLockExclusive(&g_compile_lock);
  Compiled* slot = nullptr;
  for (Compiled& c : g_compiled)
    if (c.source == source || c.source == nullptr) {
      slot = &c;
      break;
    }
  HRESULT hr = S_OK;
  if (slot != nullptr && slot->source == source) {
    *code = slot->code;
  } else {
    ID3DBlob* messages = nullptr;
    hr = D3DCompile(source, size, name, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code, &messages);
    if (messages != nullptr) messages->Release();
    if (SUCCEEDED(hr) && slot != nullptr) *slot = {source, *code};
  }
  if (SUCCEEDED(hr) && slot != nullptr) (*code)->AddRef();  // the slot's when it is new, the caller's when it was there
  ReleaseSRWLockExclusive(&g_compile_lock);
  return hr;
}

}  // namespace hsf::shaders
