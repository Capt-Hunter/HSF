// See mfg_unlock.h. Parts ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT), commit 5846378; the halfway fix is dashdogy's (RTX40MFG-Unlock, MIT).
// RTX 30 and 20: the program rewriting in third_party/mfgampereunlock is nefh's (MFGAmpereUnlock-RenoDx, MIT, commit 3c70c8b), used unchanged; the answers
// to NVIDIA's card checks are ported from MFGAdaUnlock-RenoDx's preada_admission.hpp and ngx_requirements.hpp.
#include "mfg_unlock.h"

#include <intrin.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <span>
#include <utility>

#include "../third_party/mfgampereunlock/ptx_retarget.hpp"
#include "hook_patch.h"
#include "safe_try.h"

namespace hsf::unlock {
namespace {

constexpr uint8_t RTX50_ARCH[4] = {0xB0, 0x01, 0x00, 0x00};  // 0x1b0, GB20x
constexpr uint8_t RTX40_LOW_BYTE = 0x90;                     // 0x190, AD10x
constexpr uint32_t ARCH_ADA = 0x190;
constexpr uint32_t ARCH_AMPERE = 0x170;  // RTX 30
constexpr uint32_t ARCH_TURING = 0x160;  // RTX 20
constexpr uint32_t ARCH_NONE = 0x7F0;    // higher than any card: a DLSS-G file that asks for it is refused by NGX

// ---- A module's image ----

struct Image {
  uint8_t* base = nullptr;
  size_t size = 0;
  const IMAGE_NT_HEADERS64* nt = nullptr;
};

bool ReadableMemory(const void* address, size_t bytes) {
  if (address == nullptr || bytes == 0) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(address, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
  const uintptr_t begin = reinterpret_cast<uintptr_t>(address);
  const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  return end >= begin && end - begin >= bytes;
}

bool ReadImage(HMODULE module, Image* out) {
  auto* const base = reinterpret_cast<uint8_t*>(module);
  if (module == nullptr || !ReadableMemory(base, sizeof(IMAGE_DOS_HEADER))) return false;
  const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) || dos->e_lfanew > 0x10000000) return false;
  const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  if (!ReadableMemory(nt, sizeof(IMAGE_NT_HEADERS64))) return false;
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
  *out = {base, nt->OptionalHeader.SizeOfImage, nt};
  return true;
}

// Calls visit(start, bytes, rva) for each section with (or without) code, cut to the image.
template <typename Visit>
void Sections(const Image& image, bool code, Visit visit) {
  const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(image.nt);
  for (WORD i = 0; i < image.nt->FileHeader.NumberOfSections; ++i, ++section) {
    const bool executable = (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    if (executable != code || (section->Characteristics & IMAGE_SCN_MEM_READ) == 0 || section->VirtualAddress >= image.size) continue;
    visit(image.base + section->VirtualAddress, std::min<size_t>(section->Misc.VirtualSize, image.size - section->VirtualAddress), section->VirtualAddress);
  }
}

template <typename T>
T Read(const uint8_t* p) {
  T value{};
  std::memcpy(&value, p, sizeof(value));
  return value;
}

// ---- The motion program ----
// NVIDIA keeps each GPU program in a "fatbin": a 16-byte header, then entries, each with a 64-byte header (+0 kind, +4 header bytes, +8 payload bytes,
// +16 packed bytes, +28 architecture, +40 flags, +56 unpacked bytes). Kind 1 is PTX, text the driver compiles; kind 2 is ready-made for one architecture.

constexpr uint32_t FATBIN_MAGIC = 0xBA55ED50u;
constexpr size_t FATBIN_HEADER = 16;
constexpr uint16_t KIND_PTX = 1;
constexpr uint32_t PTX_RTX40 = 89;
constexpr uint64_t FLAGS_PLAIN = 0x41;  // not packed
constexpr size_t MIDPOINTS = 104;       // "* 0.5" in the program, half for each direction

// The program in its two known namings: the same text but for the names, so its exact length tells them apart from every other program.
struct Program {
  size_t ptx_bytes;
  const char* entry_name;
  const char* descriptor_name;
  ptrdiff_t entry_name_at, descriptor_name_at;  // in the table, from the pointer to the fatbin
};
constexpr Program PROGRAMS[] = {
    {99362, "main_kernel", "dlfg_kernel", 0x10, 0x28},
    {99626, "Kernel_EstimateIntermMvecsScatter", "EstimateIntermMvecsScatter", 0x10, -0x08},
};

// LZ4's block format.
bool UnpackLz4(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size) {
  size_t in = 0, out = 0;
  const auto more = [&](size_t* length) {
    uint8_t next = 0;
    do {
      if (in >= src_size) return false;
      next = src[in++];
      *length += next;
    } while (next == 0xFF);
    return true;
  };
  while (in < src_size) {
    const uint8_t token = src[in++];
    size_t literals = token >> 4;
    if (literals == 15 && !more(&literals)) return false;
    if (literals > src_size - in || literals > dst_size - out) return false;
    std::memcpy(dst + out, src + in, literals);
    in += literals;
    out += literals;
    if (in == src_size) break;
    if (src_size - in < 2) return false;
    const size_t back = Read<uint16_t>(src + in);
    in += 2;
    if (back == 0 || back > out) return false;
    size_t match = token & 0x0F;
    if (match == 15 && !more(&match)) return false;
    match += 4;
    if (match > dst_size - out) return false;
    for (size_t i = 0; i < match; ++i) dst[out + i] = dst[out + i - back];
    out += match;
  }
  return in == src_size && out == dst_size;
}

// Where the fatbin's RTX 40 PTX entry starts, or 0.
size_t FindRtx40Ptx(const uint8_t* fat, size_t size) {
  if (size < FATBIN_HEADER || Read<uint32_t>(fat) != FATBIN_MAGIC || Read<uint16_t>(fat + 6) != FATBIN_HEADER) return 0;
  for (size_t at = FATBIN_HEADER; at + 64 <= size;) {
    const uint32_t header = Read<uint32_t>(fat + at + 4);
    const uint64_t payload = Read<uint64_t>(fat + at + 8);
    if (header < 64 || header > size - at || payload == 0 || payload > size - at - header) return 0;
    if (Read<uint16_t>(fat + at) == KIND_PTX && Read<uint32_t>(fat + at + 28) == PTX_RTX40) return at;
    at += header + static_cast<size_t>(payload);
  }
  return 0;
}

// RTX 40 program text for another card's shader model. RTX 20 also lacks a few instructions, which are written with ones it has.
bool TextForCard(std::string* text, uint32_t sm, std::string* why) {
  std::erase(*text, '\r');  // so it stays shorter than NVIDIA's own (see FixMotion)
  if (sm == 75) {
    mfgunlock::ptx::Sm75LoweringCounts counts;
    if (!mfgunlock::ptx::LowerSm75Structurally(*text, counts, *why)) return false;
  }
  static const std::string TARGET = ".target sm_89";
  const size_t at = text->find(TARGET);
  if (at == std::string::npos) { *why = "the program names no RTX 40 target"; return false; }
  text->replace(at + TARGET.size() - 2, 2, std::to_string(sm));
  return true;
}

// A new fatbin that ends after the RTX 40's PTX, rewritten: without the ready-made versions behind it the driver has to compile this one.
// only_sm: 0 on a real RTX 40. Else the fatbin holds this program alone, for that shader model: 86 on an RTX 30, 75 on an RTX 20, and 89 in the test on an
// RTX 50, where the driver would take the RTX 50's otherwise.
bool Rebuild(const uint8_t* fat, size_t size, const Program& program, bool rewrite, uint32_t only_sm, std::vector<uint8_t>* out, std::string* why) {
  const size_t entry = FindRtx40Ptx(fat, size);
  if (entry == 0) { *why = "no RTX 40 version of the program"; return false; }
  const uint32_t header = Read<uint32_t>(fat + entry + 4), packed = Read<uint32_t>(fat + entry + 16);
  const uint64_t payload = Read<uint64_t>(fat + entry + 8);
  if (packed == 0 || packed > payload) { *why = "the program is not packed as expected"; return false; }
  std::string text(program.ptx_bytes, '\0');
  if (!UnpackLz4(fat + entry + header, packed, reinterpret_cast<uint8_t*>(text.data()), text.size())) { *why = "the program could not be unpacked"; return false; }

  const std::string parameter = std::string(program.entry_name) + "_param_0";
  if (text.find(std::string(".entry ") + program.entry_name + "(") == std::string::npos ||
      text.find(".param .align 8 .b8 " + parameter + "[144]") == std::string::npos || text.find(".reg .f32 %f<1362>;") == std::string::npos) {
    *why = "the program is not the one HSF knows";
    return false;
  }
  if (rewrite) {
    static const std::string LABEL = "$L__BB0_3:", HALF = "0f3F000000;", MULTIPLY = "mul.ftz.f32 ";
    const size_t label = text.find(LABEL);
    if (label == std::string::npos || text.find(LABEL, label + 1) != std::string::npos) { *why = "the program's join label is missing or not alone"; return false; }
    const size_t line_end = text.find('\n', label);
    if (line_end == std::string::npos) { *why = "the program's join label has no line end"; return false; }
    std::vector<size_t> halves;
    for (size_t at = text.find(HALF); at != std::string::npos; at = text.find(HALF, at + 1)) {
      const size_t line = text.rfind('\n', at) + 1;  // npos + 1 is 0
      if (text.compare(line, MULTIPLY.size(), MULTIPLY) == 0) halves.push_back(at);
    }
    if (halves.size() != MIDPOINTS || halves.front() <= line_end) {
      *why = "the program has " + std::to_string(halves.size()) + " halfway multiplies, not " + std::to_string(MIDPOINTS);
      return false;
    }
    // The frame's own time (0 to 1) is in the program's parameters, 32 bytes in. The first half of the multiplies goes from this frame back, the
    // second half from the last frame on.
    std::string made = text.substr(0, line_end + 1);
    made += "ld.param.f32 %f134, [" + parameter + "+32];\r\nmov.f32 %f135, 0f3F800000;\r\nsub.ftz.f32 %f136, %f135, %f134;\r\n";
    size_t from = line_end + 1;
    for (size_t i = 0; i < halves.size(); ++i) {
      made.append(text, from, halves[i] - from);
      made += i < MIDPOINTS / 2 ? "%f136" : "%f134";
      from = halves[i] + HALF.size() - 1;  // the ; stays
    }
    made.append(text, from, std::string::npos);
    text = std::move(made);
  }
  if (only_sm != 0 && !TextForCard(&text, only_sm, why)) return false;

  const uint64_t padded = (text.size() + 1 + 7) & ~size_t{7};  // the compiler wants a null character after the text
  out->assign(fat, fat + entry + header);
  out->resize(entry + header + static_cast<size_t>(padded), 0);
  uint8_t* const p = out->data();
  std::memcpy(p + entry + header, text.data(), text.size());
  const uint64_t zero = 0, whole = out->size() - FATBIN_HEADER;
  std::memcpy(p + entry + 8, &padded, 8);
  std::memcpy(p + entry + 16, &zero, 4);
  std::memcpy(p + entry + 40, &FLAGS_PLAIN, 8);
  std::memcpy(p + entry + 56, &zero, 8);
  std::memcpy(p + 8, &whole, 8);
  if (only_sm != 0) {
    out->erase(out->begin() + FATBIN_HEADER, out->begin() + entry);
    const uint64_t alone = out->size() - FATBIN_HEADER;
    std::memcpy(out->data() + 8, &alone, 8);
    std::memcpy(out->data() + FATBIN_HEADER + 28, &only_sm, 4);
  }
  return true;
}

// ---- RTX 30 and 20: NVIDIA's own generator as code these cards can run ----
// DLSS-G has each network three times and picks by the shader model it was told: cmp eax, 89; above: PTX, 89: ready-made for RTX 40, below: ready-made for
// RTX 30. It is told RTX 40 here (see AnswerArch), so the card would get RTX 40 machine code, which it cannot run. With the jump gone it always gets the PTX,
// which the driver compiles for the card after RetargetPrograms. The test on an RTX 50 needs the same.
// The shape of the two checks is the same in every file from 310.3 to 310.9 (found by nefh, MFGAmpereUnlock-RenoDx, MIT).
std::vector<uint8_t*> FindNetworkPicks(HMODULE module) {
  Image image;
  std::vector<uint8_t*> jumps;
  if (!ReadImage(module, &image)) return jumps;
  Sections(image, true, [&](uint8_t* code, size_t size, uint32_t) {
    for (size_t at = 18; at + 140 <= size; ++at) {
      const uint8_t* const c = code + at;
      if (c[0] != 0x83 || c[1] != 0xF8 || c[2] != 0x59 || c[3] != 0x7E || c[4] > 127 || c[5 + c[4]] != 0x7C || c[-5] != 0xB9 || c[-18] != 0x48) continue;
      jumps.push_back(code + at + 3);
    }
  });
  return jumps;
}

bool PickPtxNetworks(HMODULE module) {
  const std::vector<uint8_t*> jumps = FindNetworkPicks(module);
  if (jumps.size() != 2) return false;
  static constexpr uint8_t NOTHING[2] = {0x90, 0x90};
  for (uint8_t* const jump : jumps)
    if (!hookpatch::WriteCode(jump, NOTHING, 2)) return false;
  return true;
}

// Moves the version for `sm` to the front of a fatbin and hides the rest, so every card loads the same one: an RTX 50 in the test too, which would take the
// RTX 50 text otherwise.
void KeepOnly(std::vector<unsigned char>* fat, uint32_t sm) {
  std::vector<mfgunlock::fatbin::Entry> entries;
  size_t end = 0;
  if (!mfgunlock::fatbin::Parse(*fat, entries, end) || entries.size() < 2) return;
  for (const mfgunlock::fatbin::Entry& entry : entries) {
    if (entry.kind != KIND_PTX || entry.architecture != sm) continue;
    const uint64_t whole = entry.End() - entry.offset;
    std::memmove(fat->data() + FATBIN_HEADER, fat->data() + entry.offset, static_cast<size_t>(whole));
    std::memcpy(fat->data() + 8, &whole, 8);
    return;
  }
}

// Every GPU program in the file becomes one for shader model `sm` (86 = RTX 30, 75 = RTX 20), in its own place. All are worked out first: if one cannot be
// done, nothing is written. Returns how many, or -1 with the reason.
int RetargetPrograms(HMODULE module, uint32_t sm, std::string* why) {
  Image image;
  if (!ReadImage(module, &image)) { *why = "it could not be read"; return -1; }
  const mfgunlock::ArchitectureProfile& card = sm == 75 ? mfgunlock::architecture::kTuring : mfgunlock::architecture::kAmpere;
  std::vector<std::pair<uint8_t*, std::vector<unsigned char>>> blocks;
  bool bad = false;
  Sections(image, false, [&](uint8_t* data, size_t size, uint32_t rva) {
    for (size_t at = 0; !bad && at + FATBIN_HEADER + 64 <= size;) {
      uint8_t* const fat = data + at;
      const uint64_t whole = Read<uint32_t>(fat) == FATBIN_MAGIC ? Read<uint64_t>(fat + 8) : 0;
      if (whole < 64 || whole > size - at - FATBIN_HEADER) { at += 4; continue; }
      const size_t bytes = static_cast<size_t>(whole) + FATBIN_HEADER;
      mfgunlock::ptx::Plan plan;
      std::string reason;
      const auto result = mfgunlock::ptx::Retarget({fat, bytes}, plan, reason, card);
      if (result == mfgunlock::ptx::Result::kRejected || plan.requires_external_storage || plan.replacement.size() > bytes) {
        char where[24];
        std::snprintf(where, sizeof(where), "0x%zx", rva + at);
        *why = std::string("its program at ") + where + " could not be rewritten: " + (reason.empty() ? "it no longer fits" : reason);
        bad = true;
        return;
      }
      if (result == mfgunlock::ptx::Result::kRetargeted) {
        KeepOnly(&plan.replacement, sm);
        blocks.emplace_back(fat, std::move(plan.replacement));
      }
      at += bytes;
    }
  });
  if (bad) return -1;
  if (blocks.empty()) { *why = "it holds no program HSF can rewrite"; return -1; }
  for (const auto& [fat, made] : blocks) {
    DWORD old = 0;
    if (!VirtualProtect(fat, made.size(), PAGE_READWRITE, &old)) { *why = "its memory could not be changed"; return -1; }
    std::memcpy(fat, made.data(), made.size());
    VirtualProtect(fat, made.size(), old, &old);
  }
  return static_cast<int>(blocks.size());
}

// An exported function of a module that may not have started yet (GetProcAddress could start it).
uint8_t* Export(HMODULE module, const char* name) {
  Image image;
  if (!ReadImage(module, &image) || image.size < sizeof(IMAGE_EXPORT_DIRECTORY)) return nullptr;
  const IMAGE_DATA_DIRECTORY& dir = image.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY) || dir.VirtualAddress > image.size - sizeof(IMAGE_EXPORT_DIRECTORY)) return nullptr;
  const auto* const table = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image.base + dir.VirtualAddress);
  const uint64_t limit = image.size;
  if (static_cast<uint64_t>(table->AddressOfNames) + 4ull * table->NumberOfNames > limit ||
      static_cast<uint64_t>(table->AddressOfNameOrdinals) + 2ull * table->NumberOfNames > limit ||
      static_cast<uint64_t>(table->AddressOfFunctions) + 4ull * table->NumberOfFunctions > limit)
    return nullptr;
  const size_t length = std::strlen(name) + 1;
  for (DWORD i = 0; i < table->NumberOfNames; ++i) {
    const uint32_t text = Read<uint32_t>(image.base + table->AddressOfNames + 4ull * i);
    if (static_cast<uint64_t>(text) + length > limit || std::memcmp(image.base + text, name, length) != 0) continue;
    const uint16_t ordinal = Read<uint16_t>(image.base + table->AddressOfNameOrdinals + 2ull * i);
    if (ordinal >= table->NumberOfFunctions) return nullptr;
    const uint32_t rva = Read<uint32_t>(image.base + table->AddressOfFunctions + 4ull * ordinal);
    if (rva == 0 || rva >= limit || (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size)) return nullptr;  // none, or forwarded
    return image.base + rva;
  }
  return nullptr;
}

// Where the file says which card it needs at least: an export (mov eax, 0x190; ret) that NGX reads, and the record its requirements exports fill, which
// Streamline reads (feature 0x0B, then 0x190, two stores next to each other on the stack). Found by dashdogy and ImDreamt (MIT).
std::vector<uint8_t*> FindMinimums(HMODULE module) {
  std::vector<uint8_t*> found;
  Image image;
  if (!ReadImage(module, &image)) return found;
  uint8_t* const asked = Export(module, "NVSDK_NGX_GetGPUArchitecture");
  if (asked == nullptr || static_cast<size_t>(asked - image.base) > image.size || image.size - static_cast<size_t>(asked - image.base) < 6 ||
      asked[0] != 0xB8 || asked[5] != 0xC3 || Read<uint32_t>(asked + 1) != ARCH_ADA)
    return found;
  found.push_back(asked + 1);
  for (const char* const name : {"NVSDK_NGX_D3D11_GetFeatureRequirements", "NVSDK_NGX_D3D12_GetFeatureRequirements", "NVSDK_NGX_VULKAN_GetFeatureRequirements"}) {
    uint8_t* const code = Export(module, name);
    DWORD64 base = 0;
    const auto* const function = code != nullptr ? RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(code), &base, nullptr) : nullptr;
    if (function == nullptr || base != reinterpret_cast<DWORD64>(module) || code < image.base || function->EndAddress > image.size ||
        image.base + function->EndAddress <= code)
      continue;
    const size_t size = std::min<size_t>(image.base + function->EndAddress - code, 0x600);
    std::vector<uint8_t*> here;
    for (size_t i = 8; i + 8 <= size; ++i) {
      const uint8_t* const c = code + i;
      if (c[0] != 0xC7 || c[1] != 0x44 || c[2] != 0x24 || Read<uint32_t>(c + 4) != ARCH_ADA) continue;
      for (size_t j = 0; j + 8 <= i; ++j)
        if (code[j] == 0xC7 && code[j + 1] == 0x44 && code[j + 2] == 0x24 && code[j + 3] == static_cast<uint8_t>(c[3] - 4) && Read<uint32_t>(code + j + 4) == 0x0B) {
          here.push_back(code + i + 4);
          break;
        }
    }
    if (here.size() == 1) found.push_back(here[0]);
  }
  return found;
}

// Returns how many places were changed; 0 = the file says it in a way HSF does not know.
int SetMinimum(HMODULE module, uint32_t architecture) {
  int done = 0;
  for (uint8_t* const at : FindMinimums(module)) done += hookpatch::WriteCode(at, &architecture, 4) ? 1 : 0;
  return done;
}

// The text a pointer `at` bytes from `slot` leads to is exactly `expected`, all inside the image.
bool NameIs(const Image& image, const uint8_t* slot, ptrdiff_t at, const char* expected) {
  const ptrdiff_t offset = (slot - image.base) + at;
  if (offset < 0 || static_cast<size_t>(offset) + 8 > image.size) return false;
  const uint64_t start = reinterpret_cast<uint64_t>(image.base), value = Read<uint64_t>(image.base + offset);
  const size_t length = std::strlen(expected) + 1;
  if (value < start || length > image.size || value - start > image.size - length) return false;
  return std::memcmp(reinterpret_cast<const void*>(value), expected, length) == 0;
}

// ---- This run ----

LogFunction g_log = nullptr;
std::atomic<bool> g_started{false}, g_wanted{false}, g_stood_aside{false};
std::atomic<int> g_files{0}, g_gates{0}, g_motions{0}, g_converted{0}, g_refused{0};
std::atomic<const char*> g_trouble{nullptr};
std::atomic<bool> g_late{false};
int g_pretend = 0;
uint32_t g_sm = 0;     // the shader model DLSS-G's programs are rewritten for: 86 RTX 30, 75 RTX 20, 89 the RTX 40 test; 0 = a real RTX 40
uint32_t g_says = 0;   // the test: what the card says it is
bool g_admit = false;  // RTX 30 or 20: NVIDIA's frame generation files are told RTX 40
bool g_xemfg = false;
Card g_card = Card::unknown;
SRWLOCK g_lock = SRWLOCK_INIT;            // the three below; nothing is called while it is held
std::vector<std::string> g_lines;         // kept for Poll
std::vector<HMODULE> g_done;
std::vector<std::string> g_said;
void* g_cookie = nullptr;

void Keep(std::string line) {
  AcquireSRWLockExclusive(&g_lock);
  // A file is often loaded twice, the first time only to be looked at: each line once.
  if (g_lines.size() < 64 && g_said.size() < 256 && std::find(g_said.begin(), g_said.end(), line) == g_said.end()) {
    g_said.push_back(line);
    g_lines.push_back("MFG unlock: " + std::move(line));
  }
  ReleaseSRWLockExclusive(&g_lock);
}

// The name the DLL was built with, from its export table: the NVIDIA App's copy has another file name.
bool IsDlssg(HMODULE module) {
  Image image;
  if (!ReadImage(module, &image) || image.size < sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
  const IMAGE_DATA_DIRECTORY& dir = image.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY) || dir.VirtualAddress > image.size - sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
  const DWORD name = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image.base + dir.VirtualAddress)->Name;
  static const char WANTED[] = "nvngx_dlssg.dll";
  return name != 0 && image.size >= sizeof(WANTED) && name <= image.size - sizeof(WANTED) && _strnicmp(reinterpret_cast<const char*>(image.base + name), WANTED, sizeof(WANTED)) == 0;
}

// MFG-Unlocker (known by its status export, under any file name) or the RenoDX MFG unlock add-on.
const char* OtherUnlocker() {
  if (GetModuleHandleW(L"renodx-mfgunlock.addon64") != nullptr) return "the RenoDX MFG unlock add-on";
  if (GetModuleHandleW(L"sm86_backend.dll") != nullptr) return "dlssg_for_sm86";
  HMODULE modules[1024];
  DWORD bytes = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return nullptr;
  for (DWORD i = 0; i < std::min<DWORD>(bytes / sizeof(HMODULE), 1024); ++i)
    if (GetProcAddress(modules[i], "MfgUnlockSingleModuleQuery") != nullptr) return "MFG-Unlocker";
  return nullptr;
}

std::string FileVersion(HMODULE module) {
  const HRSRC found = FindResourceW(module, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));  // 16 = RT_VERSION
  const HGLOBAL loaded = found != nullptr ? LoadResource(module, found) : nullptr;
  const auto* const data = loaded != nullptr ? static_cast<const uint8_t*>(LockResource(loaded)) : nullptr;
  const size_t size = found != nullptr ? SizeofResource(module, found) : 0;
  for (size_t at = 0; data != nullptr && at + sizeof(VS_FIXEDFILEINFO) <= size; at += 4) {
    if (Read<uint32_t>(data + at) != 0xFEEF04BDu) continue;
    const auto info = Read<VS_FIXEDFILEINFO>(data + at);
    char text[48];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(info.dwFileVersionMS), LOWORD(info.dwFileVersionMS), HIWORD(info.dwFileVersionLS), LOWORD(info.dwFileVersionLS));
    return text;
  }
  return "unknown version";
}

struct MotionPatch {
  void* memory = nullptr;
  const uint8_t* original = nullptr;
  std::vector<uint8_t*> slots;
};
bool FixMotionInternal(HMODULE module, bool rewrite, std::string* why, MotionPatch* patch);

void UndoMotionPatch(MotionPatch& patch) {
  if (patch.memory == nullptr) return;
  for (uint8_t* const slot : patch.slots) {
    DWORD old = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) continue;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), const_cast<uint8_t*>(patch.original));
    VirtualProtect(slot, 8, old, &old);
  }
  VirtualFree(patch.memory, 0, MEM_RELEASE);
  patch = {};
}

// RTX 30 and 20. Without all of the first part the card would be handed RTX 40 machine code, so a file HSF cannot convert asks for a card nobody has:
// NGX and Streamline then turn frame generation down, as they would without HSF.
void UnlockOlder(HMODULE module, const std::string& file) {
  const std::string card = g_sm == 86 ? "an RTX 30" : "an RTX 20";
  safetry::Begin("U1_older_cards");
  const ULONGLONG start = GetTickCount64();
  std::string motion, gates, why;
  const bool known = FindNetworkPicks(module).size() == 2 && !FindMinimums(module).empty();
  MotionPatch patch;
  const bool fixed = known && FixMotionInternal(module, true, &motion, &patch);  // first: it looks for NVIDIA's own version of the program
  const int programs = known ? RetargetPrograms(module, g_sm, &why) : -1;
  if (programs < 0 || !PickPtxNetworks(module)) {
    UndoMotionPatch(patch);
    if (why.empty()) why = known ? "its code could not be changed" : "it is a version HSF does not know";
    SetMinimum(module, ARCH_NONE);
    // The driver brings an old DLSS-G of its own, which NGX looks at and leaves for a newer one: no reason to worry the player.
    if (file.find("\\DriverStore\\") == std::string::npos) g_refused.fetch_add(1);
    Keep(file + ": NOT converted for " + card + ", " + why + ". Frame generation stays off with this file");
    return;
  }
  g_converted.fetch_add(1);
  const int places = SetMinimum(module, ARCH_TURING);
  Keep(file + ": " + std::to_string(programs) + " GPU programs rewritten for " + card + " in " + std::to_string(GetTickCount64() - start) +
       " ms, the driver compiles them; lowest card lowered in " + std::to_string(places) + " places");
  if (!fixed && !g_xemfg) {
    Keep(file + ": 2x only, " + motion);
    return;
  }
  if (!OpenGates(module, &gates)) {
    Keep(file + ": 2x only, " + gates);
    return;
  }
  g_gates.fetch_add(1);
  if (fixed) g_motions.fetch_add(1);
  Keep(file + ": " + gates);
  Keep(fixed ? motion : motion + " (XeMFG does not use it)");
}

// May run under the loader lock: memory work only, the log lines are kept.
void Unlock(HMODULE module) {
  AcquireSRWLockExclusive(&g_lock);
  const bool seen = std::find(g_done.begin(), g_done.end(), module) != g_done.end();
  if (!seen) g_done.push_back(module);
  ReleaseSRWLockExclusive(&g_lock);
  if (seen) return;
  g_files.fetch_add(1);
  char path[MAX_PATH] = "";
  GetModuleFileNameA(module, path, MAX_PATH);
  const std::string file = "DLSS-G " + FileVersion(module) + " (" + path + ")";
  if (const char* const other = OtherUnlocker()) {
    g_stood_aside = true;
    Keep(file + ": " + other + " is loaded, so HSF leaves the unlock to it");
    return;
  }
  if (g_pretend == 3) {
    Keep(file + ": left locked (PretendRtx40=3)");
    return;
  }
  if (g_admit) {
    UnlockOlder(module, file);
    return;
  }
  std::string motion, gates;
  const bool fixed = FixMotion(module, g_pretend != 2 && g_pretend != 5, &motion);
  if (fixed) g_motions.fetch_add(1);
  if (g_pretend == 1 || g_pretend == 2)
    Keep(PickPtxNetworks(module) ? "TEST: the networks are always the version the driver compiles" : "TEST: the network checks were not found");
  if (g_pretend == 4 || g_pretend == 5) {
    Keep(file + ": " + motion);
    return;
  }
  if (!fixed && !g_xemfg) {
    Keep(file + ": NOT unlocked, " + motion + ". 2x works as before");
    return;
  }
  const bool opened = OpenGates(module, &gates);
  if (opened) g_gates.fetch_add(1);
  if (!opened) {
    Keep(file + ": NOT unlocked, " + gates + ". 2x works as before");
    return;
  }
  Keep(file + ": " + gates);
  Keep(fixed ? motion : motion + " (XeMFG does not use it)");
}

// ---- What NVIDIA's files are told about the card ----
// RTX 30 and 20: Streamline, NGX and DLSS-G ask the driver what the card is, and drop frame generation below an RTX 40. They are told RTX 40; the game and
// everyone else get the truth. The test on an RTX 50 changes the truth first, for everyone.

struct ArchInfo {
  uint32_t version, architecture, implementation, revision;
};
using GetArchInfo = int(__cdecl*)(void* gpu, ArchInfo* info);
GetArchInfo g_real_arch = nullptr;
hookpatch::HookSet g_hooks;

// Streamline's files, NGX's core, DLSS-G, and the NVIDIA App's copies of them, which have names of their own in NGX's models folder.
bool IsRuntimePath(const wchar_t* path) {
  std::wstring lower(path);
  for (wchar_t& c : lower) c = static_cast<wchar_t>(std::towlower(c));
  if (lower.find(L"\\nvidia\\ngx\\models\\") != std::wstring::npos) return true;
  const std::wstring name = lower.substr(lower.find_last_of(L"\\/") + 1);  // npos + 1 is 0
  return name == L"_nvngx.dll" || name == L"nvngx.dll" || name.starts_with(L"nvngx_dlssg") || (name.starts_with(L"sl.") && name.ends_with(L".dll"));
}

bool CallerIsRuntime(const void* address) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module)) return false;
  wchar_t path[MAX_PATH] = L"";
  const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
  return length != 0 && length < MAX_PATH && IsRuntimePath(path);
}

// Another unlocker answers for itself. It may load after HSF (the helper loads the player's mods), so this is asked until a DLSS-G file has been seen.
bool Admit() {
  if (!g_admit || g_stood_aside) return false;
  const char* const other = g_files == 0 ? OtherUnlocker() : nullptr;
  if (other == nullptr) return true;
  g_stood_aside = true;
  Keep(std::string(other) + " is loaded, so HSF leaves this card to it");
  return false;
}

int __cdecl AnswerArch(void* gpu, ArchInfo* info) {
  const void* const caller = _ReturnAddress();
  const int result = g_real_arch(gpu, info);
  if (result != 0 || info == nullptr) return result;
  if (g_says != 0 && info->architecture > g_says) {
    info->architecture = g_says;
    info->implementation = g_says == ARCH_ADA ? 3 : 4;  // RTX 4080 (AD103), RTX 3070 (GA104), RTX 2080 (TU104)
  }
  if (info->architecture >= ARCH_TURING && info->architecture < ARCH_ADA && CallerIsRuntime(caller) && Admit()) {
    info->architecture = ARCH_ADA;
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) Keep("NVIDIA's frame generation asked what the card is and was told RTX 40");
  }
  return result;
}

std::atomic<bool> g_arch_pending{false};
std::atomic<HMODULE> g_nvapi_module{nullptr};

bool HookArch() {
  if (g_real_arch != nullptr) return true;
  const HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
  if (nvapi == nullptr) {
    // Do not call LoadLibraryW (may run under DllMain loader lock and risks search-order hijacking).
    g_arch_pending.store(true, std::memory_order_release);
    Keep("nvapi64.dll is not loaded yet; deferring card-check hook until it loads");
    return true;
  }
  using Query = void*(__cdecl*)(uint32_t);
  const auto query = reinterpret_cast<Query>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
  void* const target = query != nullptr ? query(0xD8265D24u) : nullptr;  // NvAPI_GPU_GetArchInfo
  if (target == nullptr) return false;
  const bool ok = g_hooks.Add("NvAPI_GPU_GetArchInfo", target, reinterpret_cast<void*>(&AnswerArch), reinterpret_cast<void**>(&g_real_arch), [](const char* text) { Keep(text); });
  if (ok) g_arch_pending.store(false, std::memory_order_release);
  return ok;
}

// NGX's answer to "what does frame generation need?", asked by Streamline as it starts. When NGX fails the question (the game's project id is not one the
// driver likes, or no DLSS-G file is loaded yet), Streamline falls back to RTX 40 as the minimum and drops frame generation whatever the card says. With a
// DLSS-G file there for NGX to load, the answer is then yes. Found by dashdogy (MFG-Unlocker, MIT).
struct NgxRequirement {
  uint32_t unsupported;  // bits: NGX_CARD_UNSUPPORTED, others the driver, Windows...
  uint32_t lowest_architecture;
  char lowest_windows[255];
};
struct NgxQuestion {
  uint32_t sdk, feature;
};
constexpr uint32_t NGX_FRAME_GENERATION = 11;
constexpr uint32_t NGX_CARD_UNSUPPORTED = 4;
using GetRequirements = uint32_t(__cdecl*)(void* adapter, const NgxQuestion* question, NgxRequirement* out);
GetRequirements g_real_requirements[2] = {};
uint8_t* g_req_targets[2] = {};
int g_req_count = 0;

bool DlssgFileNextTo(const void* address) {
  if (g_converted > 0) return true;
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module);
  for (const HMODULE where : {module, static_cast<HMODULE>(nullptr)}) {  // next to the asker, next to the game
    wchar_t path[MAX_PATH] = L"";
    const DWORD length = GetModuleFileNameW(where, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) continue;
    std::wstring file = path;
    file.resize(file.find_last_of(L'\\') + 1);
    if (GetFileAttributesW((file + L"nvngx_dlssg.dll").c_str()) != INVALID_FILE_ATTRIBUTES) return true;
  }
  return false;
}

uint32_t __cdecl AnswerRequirementsImpl(int slot, void* adapter, const NgxQuestion* question, NgxRequirement* out) {
  const void* const caller = _ReturnAddress();
  const uint32_t result = g_real_requirements[slot](adapter, question, out);
  if (question == nullptr || out == nullptr || question->feature != NGX_FRAME_GENERATION || !Admit()) return result;
  char line[160];
  if (result == 1) {
    if ((out->unsupported & NGX_CARD_UNSUPPORTED) == 0) return result;
    out->unsupported &= ~NGX_CARD_UNSUPPORTED;
    out->lowest_architecture = ARCH_TURING;
    std::snprintf(line, sizeof(line), "NGX turned the card down for frame generation; HSF answers yes (other reasons left: %u)", out->unsupported);
    Keep(line);
    return result;
  }
  // FeatureNotSupported, FeatureNotFound, InvalidParameter: no file yet, or the game's id.
  const bool startup = result == 0xBAD00001u || result == 0xBAD00004u || result == 0xBAD00005u;
  const bool answered = startup && CallerIsRuntime(caller) && DlssgFileNextTo(caller);
  std::snprintf(line, sizeof(line), "NGX failed the question about frame generation (0x%08x); %s", result, answered ? "HSF answers yes" : "left as it is");
  Keep(line);
  if (!answered) return result;
  *out = {};
  out->lowest_architecture = ARCH_TURING;
  strcpy_s(out->lowest_windows, "10.0.0");
  return 1;
}
uint32_t __cdecl AnswerRequirements0(void* adapter, const NgxQuestion* question, NgxRequirement* out) { return AnswerRequirementsImpl(0, adapter, question, out); }
uint32_t __cdecl AnswerRequirements1(void* adapter, const NgxQuestion* question, NgxRequirement* out) { return AnswerRequirementsImpl(1, adapter, question, out); }

void HookNgx(HMODULE module) {
  wchar_t path[MAX_PATH] = L"";
  const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) return;
  const wchar_t* const slash = wcsrchr(path, L'\\');
  const wchar_t* const name = slash != nullptr ? slash + 1 : path;
  if (_wcsicmp(name, L"_nvngx.dll") != 0 && _wcsicmp(name, L"nvngx.dll") != 0) return;
  uint8_t* const target = Export(module, "NVSDK_NGX_D3D12_GetFeatureRequirements");
  if (target == nullptr) return;
  int slot = -1;
  AcquireSRWLockExclusive(&g_lock);
  for (int i = 0; i < g_req_count; ++i)
    if (g_req_targets[i] == target) {
      ReleaseSRWLockExclusive(&g_lock);
      return;
    }
  if (g_req_count < 2) {
    slot = g_req_count++;
    g_req_targets[slot] = target;
  }
  ReleaseSRWLockExclusive(&g_lock);
  if (slot < 0) return;
  void* const hook_fn = slot == 0 ? reinterpret_cast<void*>(&AnswerRequirements0) : reinterpret_cast<void*>(&AnswerRequirements1);
  g_hooks.Add("NGX GetFeatureRequirements", target, hook_fn, reinterpret_cast<void**>(&g_real_requirements[slot]), [](const char* text) { Keep(text); });
}

// ntdll's load notification, after the DLL is mapped and before any of its code runs.
struct LoadedDll {
  ULONG flags;
  const void* full_name;
  const void* base_name;
  void* base;
  ULONG size;
};
using Notify = VOID(CALLBACK*)(ULONG, const LoadedDll*, void*);

VOID CALLBACK OnDll(ULONG reason, const LoadedDll* dll, void*) {
  const auto module = static_cast<HMODULE>(dll->base);
  if (reason == 1) {
    if (g_arch_pending.load(std::memory_order_acquire)) {
      wchar_t path[MAX_PATH] = L"";
      const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
      const wchar_t* const slash = length != 0 && length < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
      const wchar_t* const name = slash != nullptr ? slash + 1 : path;
      if (length != 0 && length < MAX_PATH && _wcsicmp(name, L"nvapi64.dll") == 0) {
        g_nvapi_module.store(module, std::memory_order_release);
      } else if (module != g_nvapi_module.load(std::memory_order_acquire) && GetModuleHandleW(L"nvapi64.dll") != nullptr) {
        HookArch();
      }
    }
    if (IsDlssg(module)) Unlock(module);
    else if (g_admit) HookNgx(module);
  } else if (reason == 2) {
    if (module == g_nvapi_module.load(std::memory_order_acquire)) g_nvapi_module.store(nullptr, std::memory_order_release);
    // Unloaded: another copy may land at the same address and needs its own unlock.
    AcquireSRWLockExclusive(&g_lock);
    std::erase(g_done, module);
    ReleaseSRWLockExclusive(&g_lock);
  }
}

// The cards in this PC now, not ones Windows remembers.
Card ReadCard() {
  std::vector<Card> found;
  DISPLAY_DEVICEW device{};
  device.cb = sizeof(device);
  for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i) {
    std::wstring id = device.DeviceID;
    for (wchar_t& c : id) c = static_cast<wchar_t>(std::towupper(c));
    const size_t vendor = id.find(L"VEN_10DE&DEV_");
    if (vendor == std::wstring::npos) continue;
    const Card card = CardFromDeviceId(static_cast<uint32_t>(std::wcstoul(id.substr(vendor + 13, 4).c_str(), nullptr, 16)));
    if (std::find(found.begin(), found.end(), card) == found.end()) found.push_back(card);
  }
  return found.empty() ? Card::unknown : found.size() > 1 ? Card::mixed : found[0];
}

bool FixMotionInternal(HMODULE module, bool rewrite, std::string* why, MotionPatch* patch) {
  Image image;
  if (!ReadImage(module, &image) || image.size < FATBIN_HEADER) { *why = "it could not be read"; return false; }
  const uint64_t start = reinterpret_cast<uint64_t>(image.base);
  // The file lists the program in several tables and which one is used is not known, so every pointer to it is changed.
  std::vector<uint8_t*> slots;
  const uint8_t* fat = nullptr;
  size_t fat_size = 0;
  const Program* program = nullptr;
  Sections(image, false, [&](uint8_t* data, size_t size, uint32_t) {
    for (size_t at = 0; at + 8 <= size; at += 8) {
      const uint64_t value = Read<uint64_t>(data + at);
      if (value < start || value - start > image.size - FATBIN_HEADER) continue;
      const auto* const candidate = reinterpret_cast<const uint8_t*>(value);
      if (Read<uint32_t>(candidate) != FATBIN_MAGIC) continue;
      const uint64_t whole = Read<uint64_t>(candidate + 8);
      if (whole > image.size - FATBIN_HEADER - (value - start)) continue;
      const size_t total = static_cast<size_t>(whole) + FATBIN_HEADER;
      for (const Program& known : PROGRAMS) {
        if (!NameIs(image, data + at, known.entry_name_at, known.entry_name) || !NameIs(image, data + at, known.descriptor_name_at, known.descriptor_name)) continue;
        // Other programs share the names in older files: the length of the text settles it.
        const size_t entry = FindRtx40Ptx(candidate, total);
        if (entry == 0 || Read<uint64_t>(candidate + entry + 56) != known.ptx_bytes) continue;
        if (fat == nullptr) {
          fat = candidate;
          fat_size = total;
          program = &known;
        }
        if (candidate == fat) slots.push_back(data + at);
      }
    }
  });
  if (program == nullptr) { *why = "its motion program was not found"; return false; }
  if (slots.size() > 32) { *why = "its motion program is listed more often than expected"; return false; }
  std::vector<uint8_t> made;
  if (!Rebuild(fat, fat_size, *program, rewrite, g_sm, &made, why)) return false;
  // DLSS-G hands the driver this pointer with the old fatbin's length, and the driver reads that much: the new one is never shorter.
  if (made.size() < fat_size) made.resize(fat_size, 0);
  void* const memory = VirtualAlloc(nullptr, made.size(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);  // kept for the process unless rolled back
  if (memory == nullptr) { *why = "no memory for the new program"; return false; }
  std::memcpy(memory, made.data(), made.size());
  size_t written = 0;
  std::vector<uint8_t*> patched_slots;
  for (uint8_t* const slot : slots) {
    DWORD old = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) continue;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), memory);
    VirtualProtect(slot, 8, old, &old);
    patched_slots.push_back(slot);
    ++written;
  }
  if (written == 0) {
    VirtualFree(memory, 0, MEM_RELEASE);
    *why = "its tables could not be changed";
    return false;
  }
  if (patch != nullptr) {
    patch->memory = memory;
    patch->original = fat;
    patch->slots = std::move(patched_slots);
  }
  *why = std::string(rewrite ? "motion program rewritten so each made frame has its own time" : "motion program left at halfway (a test)") + ", in " +
         std::to_string(written) + " of " + std::to_string(slots.size()) + " tables";
  return true;
}

}  // namespace

// NVIDIA's PCI device numbers: RTX 50 (GB20x) 0x2B80 to 0x2FFF, RTX 40 (AD10x) 0x2680 to 0x28FF, RTX 30 (GA10x) 0x2200 to 0x267F, RTX 20 (TU102, 104, 106)
// 0x1E00 to 0x1F7F. The GTX 16 cards (0x1F80 to 0x1FFF and 0x2180 to 0x21FF) are as old as RTX 20 but have no tensor cores.
Card CardFromDeviceId(uint32_t id) {
  if (id >= 0x2B80 && id < 0x3000) return Card::blackwell;
  if (id >= 0x2680 && id < 0x2900) return Card::ada;
  if (id >= 0x2200 && id < 0x2680) return Card::ampere;
  if (id >= 0x1E00 && id < 0x1F80) return Card::turing;
  if (id < 0x2680) return Card::older;
  return Card::unknown;
}

std::vector<GateHit> FindGates(HMODULE module) {
  std::vector<GateHit> hits;
  Image image;
  if (!ReadImage(module, &image)) return hits;
  Sections(image, true, [&](const uint8_t* code, size_t size, uint32_t rva) {
    for (size_t at = 0; at + 6 <= size; ++at) {
      if (code[at] == 0x3D && std::memcmp(code + at + 1, RTX50_ARCH, 4) == 0) {
        hits.push_back({static_cast<uint32_t>(rva + at), 5});
        at += 4;
      } else if (code[at] == 0x81 && code[at + 1] >= 0xF8 && std::memcmp(code + at + 2, RTX50_ARCH, 4) == 0) {
        hits.push_back({static_cast<uint32_t>(rva + at), 6});
        at += 5;
      }
    }
  });
  return hits;
}

// 310.6 and newer have two. 310.5 has three and 310.3 four: the same questions asked in more places (how many frames to offer, whether a count is allowed,
// how to generate), read in their code, and each wants the same answer.
bool GatesUsable(const std::vector<GateHit>& hits) {
  const auto of = [&](uint32_t size) { return std::count_if(hits.begin(), hits.end(), [&](const GateHit& hit) { return hit.size == size; }); };
  return hits.size() >= 2 && hits.size() <= 4 && of(5) == 1 && of(6) >= 1;
}

int ConvertForTest(HMODULE module, uint32_t sm, std::string* why) {
  g_sm = sm;
  std::string motion;
  const bool fixed = FixMotion(module, true, &motion);
  const int programs = FindNetworkPicks(module).size() == 2 ? RetargetPrograms(module, sm, why) : -1;
  if (programs < 0) {
    if (why->empty()) *why = "the network checks were not found";
    return -1;
  }
  const bool picked = PickPtxNetworks(module);
  const int places = SetMinimum(module, ARCH_TURING);
  *why = std::to_string(programs) + " programs, networks " + (picked ? "picked" : "NOT picked") + ", lowest card in " + std::to_string(places) + " places, motion: " + motion;
  return fixed && picked && places > 0 ? programs : 0;
}

bool OpenGates(HMODULE module, std::string* why) {
  const std::vector<GateHit> hits = FindGates(module);
  if (!GatesUsable(hits)) {
    *why = hits.empty() ? "its RTX 50 check was not found (another tool may have changed it already)"
                        : "it has " + std::to_string(hits.size()) + " RTX 50 checks, not a number HSF knows";
    return false;
  }
  auto* const base = reinterpret_cast<uint8_t*>(module);
  // One byte in each, so no thread can ever read half a change.
  for (const GateHit& hit : hits) {
    if (!hookpatch::WriteCode(base + hit.rva + hit.size - 4, &RTX40_LOW_BYTE, 1)) {
      *why = "its code could not be changed";
      for (const GateHit& back : hits) hookpatch::WriteCode(base + back.rva + back.size - 4, &RTX50_ARCH[0], 1);
      return false;
    }
  }
  *why = "its " + std::to_string(hits.size()) + " RTX 50 checks now let this card through (at";
  char text[16];
  for (const GateHit& hit : hits) {
    std::snprintf(text, sizeof(text), " 0x%x", hit.rva);
    *why += text;
  }
  *why += ")";
  return true;
}

bool FixMotion(HMODULE module, bool rewrite, std::string* why) { return FixMotionInternal(module, rewrite, why, nullptr); }

void Start(const wchar_t* ini_path, bool xemfg, LogFunction log) {
  if (g_started.exchange(true)) return;
  g_xemfg = xemfg;
  g_log = log;
  g_card = ReadCard();
  const bool on = GetPrivateProfileIntW(L"HSF", L"MfgUnlock", 1, ini_path) != 0;
  if (g_card == Card::blackwell) {
    const int test = static_cast<int>(GetPrivateProfileIntW(L"HSF", L"PretendRtx40", 0, ini_path));
    if ((test >= 1 && test <= 5) || test == 20 || test == 21 || test == 30 || test == 31) g_pretend = test;
  }
  Card card = g_card;
  if (g_pretend == 4 || g_pretend == 5) {
    Keep("TEST: the RTX 50 as it is, with the RTX 40's motion program (PretendRtx40=" + std::to_string(g_pretend) + ")");
    card = Card::ada;
  } else if (g_pretend != 0) {
    card = g_pretend >= 30 ? Card::ampere : g_pretend >= 20 ? Card::turing : Card::ada;
    g_says = card == Card::ampere ? ARCH_AMPERE : card == Card::turing ? ARCH_TURING : ARCH_ADA;
    if (g_pretend == 1 || g_pretend == 2) g_sm = 89;
    if (!HookArch()) {
      Keep("TEST: PretendRtx40 is set but the driver's answer could not be changed");
      g_pretend = 0;
      g_sm = g_says = 0;
      return;
    }
    Keep(std::string("TEST: this RTX 50 tells the game and DLSS-G it is an RTX ") + (card == Card::ampere ? "30" : card == Card::turing ? "20" : "40") + " (PretendRtx40=" +
         std::to_string(g_pretend) + ")");
    if (g_pretend == 21 || g_pretend == 31) return;  // the refusal as it is
  }
  const bool older = card == Card::ampere || card == Card::turing;
  if (card != Card::ada && !older) {
    if (card == Card::mixed) Keep("off: more than one kind of NVIDIA card in this PC");
    return;
  }
  if (!on) {
    Keep("off (MfgUnlock=0)");
    return;
  }
  if (older) {
    if (const char* const other = OtherUnlocker()) {
      g_stood_aside = true;
      Keep(std::string(other) + " is loaded, so HSF leaves this card to it");
      return;
    }
    if (!safetry::Allowed("U1_older_cards")) {
      g_trouble = "HSF's RTX 30/20 unlock is off after a crash. Turn it on in ADVANCED, CRASH PROTECTION, then restart the game.";
      Keep("off in CRASH PROTECTION (RTX 30/20 UNLOCK)");
      return;
    }
    g_sm = card == Card::ampere ? 86 : 75;
    if (g_pretend == 0 && !HookArch()) {
      g_trouble = "The driver's card check could not be answered, so DLSS-G stays off on this card.";
      Keep("off: the driver's answer about the card could not be changed");
      return;
    }
    g_admit = true;
    // Streamline that is running already has asked, and dropped frame generation for good.
    g_late = GetModuleHandleW(L"sl.common.dll") != nullptr;
  }
  g_wanted = true;
  Keep(older ? std::string(card == Card::ampere ? "on: an RTX 30" : "on: an RTX 20") + " gets DLSS-G, 2x to 6x (EXPERIMENTAL)" + (g_late ? ". Streamline was here before HSF" : "")
             : "on: an RTX 40 gets 3x to 6x");
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  using Register = LONG(NTAPI*)(ULONG, Notify, void*, void**);
  const auto subscribe = reinterpret_cast<Register>(GetProcAddress(ntdll, "LdrRegisterDllNotification"));
  if (subscribe == nullptr || subscribe(0, OnDll, nullptr, &g_cookie) != 0) {
    g_cookie = nullptr;
    Keep("WARNING: Windows does not say when a DLL loads, so only DLSS-G files loaded already are unlocked");
  }
  // A game that loaded DLSS-G before HSF.
  std::vector<HMODULE> modules(1024);
  DWORD bytes = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes)) return;
  modules.resize(std::min<size_t>(modules.size(), bytes / sizeof(HMODULE)));
  for (HMODULE module : modules)
    if (IsDlssg(module)) Unlock(module);
    else if (g_admit) HookNgx(module);
}

void Poll() {
  if (!g_started.load(std::memory_order_relaxed)) return;
  if (g_arch_pending.load(std::memory_order_acquire) && GetModuleHandleW(L"nvapi64.dll") != nullptr) HookArch();
  if (g_log == nullptr || !TryAcquireSRWLockExclusive(&g_lock)) return;
  std::vector<std::string> lines;
  lines.swap(g_lines);
  ReleaseSRWLockExclusive(&g_lock);
  for (const std::string& line : lines) g_log(line.c_str());
}

void Stop() {
  if (g_cookie != nullptr)
    if (const auto leave = reinterpret_cast<LONG(NTAPI*)(void*)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrUnregisterDllNotification"))) leave(g_cookie);
  g_cookie = nullptr;
  g_hooks.RemoveAll(nullptr);
}

Status Snapshot() {
  Status s;
  s.card = g_card;
  s.older = g_admit && !g_stood_aside;
  s.converted = g_converted;
  s.late = g_late;
  // One good copy is enough.
  s.trouble = g_trouble != nullptr ? g_trouble.load()
              : g_refused > 0 && g_converted == 0 ? "This game's DLSS-G file could not be made to run on an RTX 30 or 20. HSF.log says why." : nullptr;
  s.wanted = g_wanted;
  s.pretend = g_pretend != 0;
  s.stood_aside = g_stood_aside;
  s.files = g_files;
  s.gates = g_gates;
  s.motions = g_motions;
  return s;
}

}  // namespace hsf::unlock
