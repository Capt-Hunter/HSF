// Reading memory HSF knows little about, without a fault. A __try is not enough: a game's own crash handler can see the fault first and end the game
// (Death Stranding Director's Cut, issue 35). So Windows is asked first, and the bytes are only touched when they can be read.
#pragma once
#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace hsf {

constexpr size_t LONGEST_CALL = 7;  // bytes AfterCall reads before the address

constexpr DWORD CODE_PAGES = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
constexpr DWORD ANY_PAGES = CODE_PAGES | PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY;

// Whether the bytes from `from` up to `to` can be read, with one of these page protections. Asks Windows, never touches them.
inline bool Readable(uintptr_t from, uintptr_t to, DWORD protections = ANY_PAGES) {
  while (from < to) {
    MEMORY_BASIC_INFORMATION info = {};
    if (VirtualQuery(reinterpret_cast<const void*>(from), &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0 || (info.Protect & protections) == 0) {
      return false;
    }
    from = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
  }
  return true;
}

// Whether a copy of `bytes` from `from` runs into memory that cannot be read. Only a copy into another page is looked at. Within one page there is nothing to ask, so nearly every call is free.
inline bool RunsOff(const void* from, size_t bytes) {
  const uintptr_t first = reinterpret_cast<uintptr_t>(from), last = first + bytes - 1;
  return bytes != 0 && (first >> 12) != (last >> 12) && !Readable(first, last + 1);
}

// Whether a value found on the stack is a return address: `address` must follow a call instruction, E8 rel32, or FF /2 through a register or memory.
// The stack also holds values that are no return address, such as a DLL's base, with nothing readable before them. The __try is only left for a DLL that unloads between the check and the read.
inline bool AfterCall(uintptr_t address) {
  if (address < 0x10000 || !Readable(address - LONGEST_CALL, address, CODE_PAGES)) return false;
  const auto* const p = reinterpret_cast<const uint8_t*>(address);
  __try {
    if (p[-5] == 0xE8) return true;
    if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;  // call [rip+disp32] or [reg+disp32]
    if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;  // call [reg+disp8]
    if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;  // call reg or [reg]
    if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return true;  // call [reg+index*scale+disp32]
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return false;
}

}  // namespace hsf
