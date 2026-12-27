// Offline test of HSF's patcher (src/sl_game.cpp) on made-up functions, no game needed: the full length decoder for starts HSF's short list does not know (H3), a function
// that is not 8-byte aligned, and the safe-try switch that turns the decoder off for a game.   hook_test   (exit code 0 = all passed)
#include "../src/hook_patch.h"
#include "../src/safe_try.h"
#include "../src/sl_game.h"

#include <windows.h>

#include <MinHook.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "  ok  " : "  FAIL", what);
  if (!ok) ++g_failures;
}

using IntFn = int (*)();
IntFn g_real_a = nullptr, g_real_b = nullptr, g_real_c = nullptr, g_real_d = nullptr;
int HookA() { return g_real_a() + 10; }
int HookB() { return g_real_b() + 10; }
int HookC() { return g_real_c() + 10; }
int HookD() { return g_real_d() + 10; }

size_t Decode(std::initializer_list<uint8_t> bytes, hsf::slgame::MovedFix* fixes, size_t* count) {
  uint8_t code[32] = {};
  std::memcpy(code, bytes.begin(), bytes.size());
  *count = 99;
  return hsf::slgame::PrologueLengthDecoded(code, 5, fixes, count);
}

void TestDecoder() {
  hsf::slgame::MovedFix f[hsf::slgame::MAX_RIP_LOADS];
  size_t n = 0;
  Check(Decode({0xEB, 0x05}, f, &n) == 0, "decoder: a short jump at the start is refused");
  Check(Decode({0xC3}, f, &n) == 0, "decoder: a return before 5 bytes is refused");
  Check(Decode({0x48, 0x89, 0x5C, 0x24, 0x08}, f, &n) == 5 && n == 0, "decoder: mov [rsp+8], rbx is 5 bytes, nothing to fix");
  Check(Decode({0xE8, 0x10, 0, 0, 0}, f, &n) == 5 && n == 1 && f[0].disp_at == 1 && f[0].end == 5 && !f[0].is_jump, "decoder: a call rel32 is moved with a new displacement");
  Check(Decode({0xE9, 0x10, 0, 0, 0}, f, &n) == 5 && n == 1 && f[0].is_jump, "decoder: a jmp rel32 ends the moved bytes");
  Check(Decode({0x8B, 0x05, 0x10, 0, 0, 0}, f, &n) == 6 && n == 1 && f[0].disp_at == 2 && f[0].end == 6, "decoder: mov eax, [rip+d] (not on the short list)");
  Check(Decode({0x80, 0x3D, 0x10, 0, 0, 0, 0x01}, f, &n) == 7 && n == 1 && f[0].disp_at == 2 && f[0].end == 7, "decoder: cmp byte [rip+d], 1 has its displacement before the immediate");
  Check(Decode({0x0F, 0x84, 0xFA, 0xFF, 0xFF, 0xFF}, f, &n) == 0, "decoder: a branch back into the moved bytes is refused");
  Check(hsf::slgame::PrologueLength(std::initializer_list<uint8_t>{0x8B, 0x05, 0x10, 0, 0, 0, 0, 0}.begin(), 5) == 0, "short list: does not know mov eax, [rip+d]");
}

void TestHooks() {
  auto* const page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
  // A: mov eax, [rip+d] (the 41 at page+0x100); add eax, 1; ret
  uint8_t* const a = page;
  const int32_t to_data = 0x100 - 6;
  a[0] = 0x8B;
  a[1] = 0x05;
  std::memcpy(a + 2, &to_data, 4);
  const uint8_t a_rest[] = {0x83, 0xC0, 0x01, 0xC3};
  std::memcpy(a + 6, a_rest, sizeof(a_rest));
  const int forty_one = 41;
  std::memcpy(page + 0x100, &forty_one, 4);
  // B, not 8-byte aligned: push rbx; mov eax, 7; pop rbx; ret
  uint8_t* const b = page + 0x203;
  const uint8_t b_code[] = {0x53, 0xB8, 0x07, 0x00, 0x00, 0x00, 0x5B, 0xC3};
  std::memcpy(b, b_code, sizeof(b_code));
  // C: as A, for the safe-try switch
  uint8_t* const c = page + 0x300;
  const int32_t c_to_data = 0x100 - 0x300 - 6;
  c[0] = 0x8B;
  c[1] = 0x05;
  std::memcpy(c + 2, &c_to_data, 4);
  std::memcpy(c + 6, a_rest, sizeof(a_rest));

  const auto call_a = reinterpret_cast<IntFn>(a), call_b = reinterpret_cast<IntFn>(b), call_c = reinterpret_cast<IntFn>(c);
  Check(call_a() == 42 && call_b() == 7 && call_c() == 42, "the functions alone give 42, 7, 42");
  Check(hsf::slgame::HookFunction("decoder_a", a, reinterpret_cast<void*>(&HookA), reinterpret_cast<void**>(&g_real_a), nullptr), "A hooked through the decoder");
  Check(call_a() == 52, "A: the moved load relative to rip still reads 41 (52 through HSF's hook)");
  Check(hsf::slgame::HookFunction("unaligned_b", b, reinterpret_cast<void*>(&HookB), reinterpret_cast<void**>(&g_real_b), nullptr), "B (not 8-byte aligned) hooked");
  Check(call_b() == 17, "B: 17 through HSF's hook");
  hsf::slgame::UnhookFunctions();
  Check(call_a() == 42 && call_b() == 7, "unhooked: the bytes are back");

  // D: 2-byte aligned, not 8 (XeMFG 2 bytes into DLSS-G's generator): push rsi; push rdi; sub rsp, 0x260; add rsp, 0x260; mov eax, 9; pop rdi; pop rsi; ret (the start seen in the logs)
  uint8_t* const d = page + 0x402;
  const uint8_t d_code[] = {0x56, 0x57, 0x48, 0x81, 0xEC, 0x60, 0x02, 0x00, 0x00, 0x48, 0x81, 0xC4, 0x60, 0x02, 0x00, 0x00, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x5F, 0x5E, 0xC3};
  std::memcpy(d, d_code, sizeof(d_code));
  const auto call_d = reinterpret_cast<IntFn>(d);

  // A game where the decoder was in use when it went down: the decoder is off, and C is left alone as before.
  wchar_t temp[MAX_PATH], exe[MAX_PATH];
  GetTempPathW(MAX_PATH, temp);
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  const std::wstring file = std::wstring(temp) + L"hsf_hook_test_safe_try.ini";
  const wchar_t* const section = std::wcsrchr(exe, L'\\') + 1;
  WritePrivateProfileStringW(section, L"H3_decoder_off", L"1", file.c_str());
  hsf::safetry::Init(file.c_str(), nullptr);
  Check(!hsf::slgame::HookFunction("decoder_off_c", c, reinterpret_cast<void*>(&HookC), reinterpret_cast<void**>(&g_real_c), nullptr), "decoder off for this game: C left alone");
  Check(call_c() == 42, "C unchanged");
  // The decoder off does not touch a known start that is only unaligned (0.10.3: XeMFG had failed in every launch after one bad one).
  Check(hsf::slgame::HookFunction("unaligned_d", d, reinterpret_cast<void*>(&HookD), reinterpret_cast<void**>(&g_real_d), nullptr), "decoder off: D (2-byte aligned, known start) still hooked");
  Check(call_d() == 19, "D: 19 through HSF's hook (spin written first, then the jump)");
  hsf::slgame::UnhookFunctions();
  Check(call_d() == 9, "D unhooked: the bytes are back");
  // Its own way off: D is left alone.
  WritePrivateProfileStringW(section, L"H4_unaligned_off", L"1", file.c_str());
  hsf::safetry::Init(file.c_str(), nullptr);
  Check(!hsf::slgame::HookFunction("unaligned_off_d", d, reinterpret_cast<void*>(&HookD), reinterpret_cast<void**>(&g_real_d), nullptr), "unaligned off for this game: D left alone");
  Check(call_d() == 9, "D unchanged");
  DeleteFileW(file.c_str());
  hsf::slgame::UnhookFunctions();
}

int Seven() { return 7; }
int Eight() { return 8; }
IntFn g_tool_real = nullptr;
int ToolHook() { return g_tool_real() + 100; }

// HSF's stub for the plugin route: in free bytes of a module (here this test's own), so a tool that looks up the function's module (ReLimiter) finds one. It jumps to a relay
// that can be pointed elsewhere, as at unload.
void TestModuleCave() {
  using namespace hsf::hookpatch;
  uint8_t* const stub = ModuleCave(reinterpret_cast<const void*>(&Seven), 14);
  Check(stub != nullptr, "cave: this module has free bytes after its code");
  if (stub == nullptr) return;
  HMODULE owner = nullptr, self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(stub), &owner);
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Seven), &self);
  Check(owner != nullptr && owner == self, "cave: the stub belongs to the module of the function it stands for");
  Check((reinterpret_cast<uintptr_t>(stub + 6) & 7) == 0, "cave: the jump's address is 8-byte aligned");
  MEMORY_BASIC_INFORMATION mbi{};
  VirtualQuery(stub, &mbi, sizeof(mbi));
  const DWORD protect_before = mbi.Protect;
  auto* const relay = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
  WriteAbsoluteJump(relay, reinterpret_cast<const void*>(&Seven));
  uint8_t jump[14];
  WriteAbsoluteJump(jump, relay);
  Check(WriteCode(stub, jump, sizeof(jump)), "cave: the stub is written into the module's read-only code");
  VirtualQuery(stub, &mbi, sizeof(mbi));
  Check(mbi.Protect == protect_before, "cave: the page's protection is put back");
  const auto call = reinterpret_cast<IntFn>(stub);
  Check(call() == 7, "cave: the stub leads through the relay (7)");
  PointRelay(relay, reinterpret_cast<const void*>(&Eight));
  Check(call() == 8, "cave: the relay pointed elsewhere, the stub unchanged (8)");
  // A tool hooks the stub with MinHook, as ReLimiter does: its trampoline keeps the relay as the target, so pointing the relay still works under it.
  const bool hooked = MH_Initialize() == MH_OK && MH_CreateHook(stub, reinterpret_cast<void*>(&ToolHook), reinterpret_cast<void**>(&g_tool_real)) == MH_OK && MH_EnableHook(stub) == MH_OK;
  Check(hooked && call() == 108, "cave: a MinHook hook on the stub reaches the relay (108)");
  PointRelay(relay, reinterpret_cast<const void*>(&Seven));
  Check(hooked && call() == 107, "cave: under the MinHook hook, pointing the relay still works (107)");
  MH_DisableHook(stub);
  MH_RemoveHook(stub);
  MH_Uninitialize();
  Check(ModuleCave(reinterpret_cast<const void*>(&Seven), 14) != stub, "cave: used bytes are not handed out again");
  uint8_t on_stack = 0;
  Check(ModuleCave(&on_stack, 14) == nullptr, "cave: memory in no module has none");
}

// One Hook, several functions: Streamline can name another copy's function and then the first again, and a function can lead to HSF through a stub of HSF's own.
// Hooking such a function a second time used to save HSF's own jump as "the real function": HSF then called itself for good (Cyberpunk 2077's black screen).
IntFn g_real_e = nullptr;
int g_depth_e = 0;
int HookE() {
  if (g_depth_e > 3) return -10000;  // in a loop
  ++g_depth_e;
  const int result = g_real_e() + 10;
  --g_depth_e;
  return result;
}

// mov [rsp+8], rbx; mov eax, value; ret
uint8_t* MakeReturn(uint8_t* at, uint8_t value) {
  const uint8_t code[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0xB8, value, 0, 0, 0, 0xC3};
  std::memcpy(at, code, sizeof(code));
  return at;
}

void TestNoLoop() {
  using namespace hsf::hookpatch;
  auto* const page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
  uint8_t* const one = MakeReturn(page, 1);
  uint8_t* const two = MakeReturn(page + 64, 2);
  const auto call_one = reinterpret_cast<IntFn>(one);
  const auto call_two = reinterpret_cast<IntFn>(two);
  Hook hook{"no_loop", reinterpret_cast<void*>(&HookE), reinterpret_cast<void**>(&g_real_e)};
  Check(Install(hook, one, nullptr) && call_one() == 11, "loop: the first function is hooked (11)");
  Check(Install(hook, two, nullptr) && call_two() == 12, "loop: the second function is hooked (12)");
  Check(Install(hook, one, nullptr) && call_one() == 11, "loop: back to the first, still 11, HSF does not call itself");
  Check(Install(hook, two, nullptr) && call_two() == 12, "loop: and to the second again (12)");

  // A tool's own jump on top of the first function, then Streamline names it again.
  const bool on_top = MH_Initialize() == MH_OK && MH_CreateHook(one, reinterpret_cast<void*>(&ToolHook), reinterpret_cast<void**>(&g_tool_real)) == MH_OK && MH_EnableHook(one) == MH_OK;
  Check(on_top && Install(hook, one, nullptr) && call_one() == 111, "loop: under another tool's hook, named again (111)");
  MH_DisableHook(one);
  MH_RemoveHook(one);
  MH_Uninitialize();

  // A stub that jumps to a relay that jumps to HSF's hook: HSF's own way in, not a function to hook.
  uint8_t* const relay = page + 256;
  uint8_t* const stub = page + 320;
  WriteAbsoluteJump(relay, reinterpret_cast<const void*>(&HookE));
  WriteAbsoluteJump(stub, relay);
  uint8_t before[14];
  std::memcpy(before, stub, sizeof(before));
  Check(Install(hook, stub, nullptr) && std::memcmp(before, stub, sizeof(before)) == 0, "loop: HSF's own stub is left as it is");
  Check(reinterpret_cast<IntFn>(stub)() == 11, "loop: a call through it reaches the function once (11)");
  Check(LeadsTo(stub, reinterpret_cast<const void*>(&HookE)) && !LeadsTo(reinterpret_cast<const void*>(g_real_e), reinterpret_cast<const void*>(&HookE)), "loop: what HSF calls as the real function does not lead back to HSF");

  Remove(hook, nullptr);
  Check(call_one() == 1 && call_two() == 2, "loop: after the unload both functions have their own bytes back");
}

}  // namespace

int main() {
  TestDecoder();
  TestHooks();
  TestModuleCave();
  TestNoLoop();
  std::printf(g_failures == 0 ? "all passed\n" : "%d FAILED\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
