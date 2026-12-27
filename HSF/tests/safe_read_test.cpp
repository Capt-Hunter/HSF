// Checks how HSF tells a return address on the stack from any other value (src/safe_read.h), and that a copy past readable memory is seen before it is made. No fault may happen, not even one that is caught: a game's crash handler would see it.
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <intrin.h>

#include "../src/safe_read.h"

static int g_failed = 0;
static int g_faults = 0;
static void Check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failed;
}
// Stands for the game's crash handler: it is called before any __except.
static LONG CALLBACK CountFault(EXCEPTION_POINTERS*) {
  ++g_faults;
  return EXCEPTION_CONTINUE_SEARCH;
}
__declspec(noinline) static uintptr_t ReturnAddress() { return reinterpret_cast<uintptr_t>(_ReturnAddress()); }

int main() {
  void* const handler = AddVectoredExceptionHandler(1, CountFault);

  // The handler does see a fault that a __try swallows, so the counts below mean something.
  auto* const nothing = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x3000, MEM_RESERVE, PAGE_NOACCESS));
  volatile uint8_t byte = 0;
  __try {
    byte = *static_cast<volatile uint8_t*>(nothing);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  Check(g_faults == 1, "a caught fault still reaches the crash handler");
  g_faults = 0;

  // The case from issue 35: an address at the start of readable memory, with nothing before it.
  auto* const code = nothing + 0x1000;
  VirtualAlloc(code, 0x1000, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  std::memset(code, 0xE8, 0x1000);
  bool none = true;
  for (size_t i = 0; i < hsf::LONGEST_CALL; ++i) none = none && !hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + i);
  Check(none, "the first bytes after unreadable memory are no return address");
  Check(hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + hsf::LONGEST_CALL), "the first address with enough code before it is looked at");
  Check(hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + 0x1000), "a call that ends its page is found");
  Check(!hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + 0x1001), "an address past the end of the code is not");
  DWORD old = 0;
  for (DWORD protect : {PAGE_READONLY, PAGE_EXECUTE, PAGE_NOACCESS, PAGE_EXECUTE_READ | PAGE_GUARD}) {
    VirtualProtect(code, 0x1000, protect, &old);
    char what[64];
    std::snprintf(what, sizeof(what), "memory with protection 0x%lx is left alone", protect);
    Check(!hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + 0x100), what);
  }
  VirtualProtect(code, 0x1000, PAGE_EXECUTE_READWRITE, &old);

  // Two code pages with different protection, and a call across them.
  VirtualAlloc(code + 0x1000, 0x1000, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  std::memset(code, 0x90, 0x2000);
  code[0xFFE] = 0xE8;
  VirtualProtect(code + 0x1000, 0x1000, PAGE_EXECUTE_READ, &old);
  Check(hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + 0x1003), "a call across two pages is found");

  // Each form of call, and code that is none.
  VirtualProtect(code + 0x1000, 0x1000, PAGE_EXECUTE_READWRITE, &old);
  const auto after = [&](std::initializer_list<uint8_t> bytes) {
    std::memset(code, 0x90, 0x100);
    std::memcpy(code + 0x40, bytes.begin(), bytes.size());
    return hsf::AfterCall(reinterpret_cast<uintptr_t>(code) + 0x40 + bytes.size());
  };
  Check(after({0xE8, 1, 0, 0, 0}), "call rel32");
  Check(after({0xFF, 0x15, 1, 0, 0, 0}), "call [rip+disp32]");
  Check(after({0xFF, 0x94, 0xC8, 1, 0, 0, 0}), "call [rax+rcx*8+disp32]");
  Check(after({0xFF, 0x50, 0x40}), "call [rax+disp8]");
  Check(after({0xFF, 0xD0}), "call rax");
  Check(!after({0x48, 0x89, 0x5C, 0x24, 0x08}), "mov is no call");

  // Copies: past the end of what is there, up to it, and across two pages that are both there.
  Check(hsf::RunsOff(code + 0x1F00, 0x200), "a copy past the end of readable memory is seen");
  Check(!hsf::RunsOff(code + 0x1F00, 0x100), "a copy up to the end is fine");
  Check(!hsf::RunsOff(code + 0xF00, 0x200), "a copy across two readable pages is fine");

  // Real values: a return address, and a DLL's base.
  Check(hsf::AfterCall(ReturnAddress()), "a real return address");
  Check(!hsf::AfterCall(reinterpret_cast<uintptr_t>(GetModuleHandleW(L"kernel32.dll"))), "a DLL's base");
  Check(!hsf::AfterCall(0) && !hsf::AfterCall(3) && !hsf::AfterCall(UINTPTR_MAX), "values that are no address");

  std::printf("faults: %d\n", g_faults);
  Check(g_faults == 0, "no fault in any of it");
  RemoveVectoredExceptionHandler(handler);
  std::printf("%s\n", g_failed == 0 ? "ALL OK" : "FAILED");
  return g_failed == 0 ? 0 : 1;
}
