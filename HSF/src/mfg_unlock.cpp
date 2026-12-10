// See mfg_unlock.h. Parts ported from MFGAdaUnlock-RenoDx by ImDreamt (MIT), commit 5846378; the halfway fix is dashdogy's (RTX40MFG-Unlock, MIT).
#include "mfg_unlock.h"

#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <mutex>

#include "hook_patch.h"

namespace hsf::unlock {
namespace {

constexpr uint8_t RTX50_ARCH[4] = {0xB0, 0x01, 0x00, 0x00};  // 0x1b0, GB20x
constexpr uint8_t RTX40_LOW_BYTE = 0x90;                     // 0x190, AD10x
constexpr uint32_t ARCH_ADA = 0x190;

// ---- A module's image ----

struct Image {
  uint8_t* base = nullptr;
  size_t size = 0;
  const IMAGE_NT_HEADERS64* nt = nullptr;
};

bool ReadImage(HMODULE module, Image* out) {
  auto* const base = reinterpret_cast<uint8_t*>(module);
  const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (module == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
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

// A new fatbin that ends after the RTX 40's PTX, rewritten: without the ready-made versions behind it the driver has to compile this one.
// only_sm: 0 on a real RTX 40. In the test on an RTX 50 the fatbin holds this program alone, for that shader model, or the driver would take the RTX 50's.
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

  const uint64_t padded = (text.size() + 7) & ~size_t{7};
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
    static const std::string TARGET = ".target sm_89";
    const auto at = std::search(out->begin(), out->end(), TARGET.begin(), TARGET.end());
    if (at == out->end()) { *why = "the program names no RTX 40 target"; return false; }
    *(at + TARGET.size() - 1) = static_cast<uint8_t>('0' + only_sm % 10);
  }
  return true;
}

// ---- Test only: NVIDIA's own generator on an RTX 50 that says it is an RTX 40 ----
// DLSS-G has each network three times and picks by the shader model it was told: cmp eax, 89; above: PTX, 89: ready-made for RTX 40, below: ready-made for
// RTX 30. An RTX 50 in disguise would get RTX 40 machine code, which it cannot run. With the jump gone it always gets the PTX, which its driver compiles.
// The shape of the two checks is the same in every file from 310.3 to 310.9 (found by nefh, MFGAmpereUnlock-RenoDx, MIT).
int PickPtxNetworks(HMODULE module) {
  Image image;
  if (!ReadImage(module, &image)) return 0;
  std::vector<uint8_t*> jumps;
  Sections(image, true, [&](uint8_t* code, size_t size, uint32_t) {
    for (size_t at = 18; at + 140 <= size; ++at) {
      const uint8_t* const c = code + at;
      if (c[0] != 0x83 || c[1] != 0xF8 || c[2] != 0x59 || c[3] != 0x7E || c[4] > 127 || c[5 + c[4]] != 0x7C || c[-5] != 0xB9 || c[-18] != 0x48) continue;
      jumps.push_back(code + at + 3);
    }
  });
  if (jumps.size() != 2) return 0;
  static constexpr uint8_t NOTHING[2] = {0x90, 0x90};
  for (uint8_t* const jump : jumps) hookpatch::WriteCode(jump, NOTHING, 2);
  return 2;
}

// Every program's RTX 40 PTX becomes the only one in its fatbin, as `sm` (86 = RTX 30). Returns how many, or -1 when one could not be done.
int RetargetPrograms(HMODULE module, uint32_t sm) {
  Image image;
  if (!ReadImage(module, &image)) return -1;
  int done = 0;
  bool bad = false;
  Sections(image, false, [&](uint8_t* data, size_t size, uint32_t) {
    for (size_t at = 0; at + FATBIN_HEADER + 64 <= size; at += 4) {
      uint8_t* const fat = data + at;
      if (Read<uint32_t>(fat) != FATBIN_MAGIC || Read<uint64_t>(fat + 8) > size - at - FATBIN_HEADER) continue;
      const size_t entry = FindRtx40Ptx(fat, static_cast<size_t>(Read<uint64_t>(fat + 8)) + FATBIN_HEADER);
      if (entry == 0) continue;
      const uint64_t whole = Read<uint32_t>(fat + entry + 4) + Read<uint64_t>(fat + entry + 8);
      const uint32_t packed = Read<uint32_t>(fat + entry + 16);
      std::vector<uint8_t> made(fat + entry, fat + entry + whole);
      uint8_t* const text = made.data() + Read<uint32_t>(fat + entry + 4);
      // The target line stands near the start, so its letters are stored as they are in the packed text.
      static const std::string TARGET = "sm_89";
      uint8_t* const found = std::search(text, text + std::min<size_t>(packed, 600), TARGET.begin(), TARGET.end());
      if (found == text + std::min<size_t>(packed, 600)) { bad = true; continue; }
      found[4] = static_cast<uint8_t>('0' + sm % 10);
      std::memcpy(made.data() + 28, &sm, 4);
      DWORD old = 0;
      if (!VirtualProtect(fat, FATBIN_HEADER + made.size(), PAGE_READWRITE, &old)) { bad = true; continue; }
      std::memcpy(fat + FATBIN_HEADER, made.data(), made.size());
      std::memcpy(fat + 8, &whole, 8);
      VirtualProtect(fat, FATBIN_HEADER + made.size(), old, &old);
      ++done;
    }
  });
  return bad ? -1 : done;
}

// The text a pointer `at` bytes from `slot` leads to is exactly `expected`, all inside the image.
bool NameIs(const Image& image, const uint8_t* slot, ptrdiff_t at, const char* expected) {
  const ptrdiff_t offset = (slot - image.base) + at;
  if (offset < 0 || static_cast<size_t>(offset) + 8 > image.size) return false;
  const uint64_t start = reinterpret_cast<uint64_t>(image.base), value = Read<uint64_t>(image.base + offset);
  const size_t length = std::strlen(expected) + 1;
  if (value < start || value - start + length > image.size) return false;
  return std::memcmp(reinterpret_cast<const void*>(value), expected, length) == 0;
}

// ---- This run ----

LogFunction g_log = nullptr;
std::atomic<bool> g_started{false}, g_wanted{false}, g_stood_aside{false};
std::atomic<int> g_files{0}, g_gates{0}, g_motions{0};
int g_pretend = 0;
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
  if (g_lines.size() < 64 && std::find(g_said.begin(), g_said.end(), line) == g_said.end()) {
    g_said.push_back(line);
    g_lines.push_back("MFG unlock: " + std::move(line));
  }
  ReleaseSRWLockExclusive(&g_lock);
}

// The name the DLL was built with, from its export table: the NVIDIA App's copy has another file name.
bool IsDlssg(HMODULE module) {
  Image image;
  if (!ReadImage(module, &image)) return false;
  const IMAGE_DATA_DIRECTORY& dir = image.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY) || dir.VirtualAddress > image.size - sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
  const DWORD name = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image.base + dir.VirtualAddress)->Name;
  static const char WANTED[] = "nvngx_dlssg.dll";
  return name != 0 && name <= image.size - sizeof(WANTED) && _strnicmp(reinterpret_cast<const char*>(image.base + name), WANTED, sizeof(WANTED)) == 0;
}

// MFG-Unlocker (known by its status export, under any file name) or the RenoDX MFG unlock add-on.
const char* OtherUnlocker() {
  if (GetModuleHandleW(L"renodx-mfgunlock.addon64") != nullptr) return "the RenoDX MFG unlock add-on";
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
  std::string motion, gates;
  const bool fixed = FixMotion(module, g_pretend != 2 && g_pretend != 5, &motion);
  if (fixed) g_motions.fetch_add(1);
  if (g_pretend == 1 || g_pretend == 2 || g_pretend == 6) {
    Keep("TEST: " + std::to_string(PickPtxNetworks(module)) + " network checks always pick the version the driver compiles");
    if (g_pretend == 6) Keep("TEST: " + std::to_string(RetargetPrograms(module, 86)) + " programs rebuilt as RTX 30 code");
  }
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
    if (IsDlssg(module)) Unlock(module);
  } else if (reason == 2) {
    // Unloaded: another copy may land at the same address and needs its own unlock.
    AcquireSRWLockExclusive(&g_lock);
    std::erase(g_done, module);
    ReleaseSRWLockExclusive(&g_lock);
  }
}

// ---- The test: an RTX 50 that says it is an RTX 40 ----

struct ArchInfo {
  uint32_t version, architecture, implementation, revision;
};
using GetArchInfo = int(__cdecl*)(void* gpu, ArchInfo* info);
GetArchInfo g_real_arch = nullptr;
hookpatch::HookSet g_test_hooks;

int __cdecl PretendArch(void* gpu, ArchInfo* info) {
  const int result = g_real_arch(gpu, info);
  if (result == 0 && info != nullptr && info->architecture > ARCH_ADA) {
    info->architecture = ARCH_ADA;
    info->implementation = 3;  // AD103, RTX 4080
  }
  return result;
}

bool StartPretending() {
  const HMODULE nvapi = LoadLibraryW(L"nvapi64.dll");
  using Query = void*(__cdecl*)(uint32_t);
  const auto query = nvapi != nullptr ? reinterpret_cast<Query>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
  void* const target = query != nullptr ? query(0xD8265D24u) : nullptr;  // NvAPI_GPU_GetArchInfo
  return target != nullptr && g_test_hooks.Add("NvAPI_GPU_GetArchInfo", target, reinterpret_cast<void*>(&PretendArch), reinterpret_cast<void**>(&g_real_arch),
                                               [](const char* text) { Keep(text); });
}

// The cards in this PC now, not ones Windows remembers.
Card ReadCard() {
  bool ada = false, blackwell = false, older = false, unknown = false;
  DISPLAY_DEVICEW device{};
  device.cb = sizeof(device);
  for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i) {
    std::wstring id = device.DeviceID;
    for (wchar_t& c : id) c = static_cast<wchar_t>(std::towupper(c));
    const size_t vendor = id.find(L"VEN_10DE&DEV_");
    if (vendor == std::wstring::npos) continue;
    switch (CardFromDeviceId(static_cast<uint32_t>(std::wcstoul(id.substr(vendor + 13, 4).c_str(), nullptr, 16)))) {
      case Card::ada: ada = true; break;
      case Card::blackwell: blackwell = true; break;
      case Card::older: older = true; break;
      default: unknown = true; break;
    }
  }
  const int kinds = ada + blackwell + older + unknown;
  return kinds == 0 ? Card::unknown : kinds > 1 ? Card::mixed : ada ? Card::ada : blackwell ? Card::blackwell : older ? Card::older : Card::unknown;
}

}  // namespace

// NVIDIA's PCI device numbers: RTX 50 (GB20x) 0x2B80 to 0x2FFF, RTX 40 (AD10x) 0x2680 to 0x28FF, before that RTX 30, RTX 20 and older.
Card CardFromDeviceId(uint32_t id) {
  if (id >= 0x2B80 && id < 0x3000) return Card::blackwell;
  if (id >= 0x2680 && id < 0x2900) return Card::ada;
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
  *why = "its " + std::to_string(hits.size()) + " RTX 50 checks now let an RTX 40 through (at";
  char text[16];
  for (const GateHit& hit : hits) {
    std::snprintf(text, sizeof(text), " 0x%x", hit.rva);
    *why += text;
  }
  *why += ")";
  return true;
}

bool FixMotion(HMODULE module, bool rewrite, std::string* why) {
  Image image;
  if (!ReadImage(module, &image)) { *why = "it could not be read"; return false; }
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
  const uint32_t only_sm = g_pretend == 1 || g_pretend == 2 ? 89 : g_pretend == 6 ? 86 : 0;
  if (!Rebuild(fat, fat_size, *program, rewrite, only_sm, &made, why)) return false;
  void* const memory = VirtualAlloc(nullptr, made.size(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);  // kept for the process
  if (memory == nullptr) { *why = "no memory for the new program"; return false; }
  std::memcpy(memory, made.data(), made.size());
  size_t written = 0;
  for (uint8_t* const slot : slots) {
    DWORD old = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) continue;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), memory);
    VirtualProtect(slot, 8, old, &old);
    ++written;
  }
  if (written == 0) {
    VirtualFree(memory, 0, MEM_RELEASE);
    *why = "its tables could not be changed";
    return false;
  }
  *why = std::string(rewrite ? "motion program rewritten so each made frame has its own time" : "motion program left at halfway (a test)") + ", in " +
         std::to_string(written) + " of " + std::to_string(slots.size()) + " tables";
  return true;
}

void Start(const wchar_t* ini_path, bool xemfg, LogFunction log) {
  if (g_started.exchange(true)) return;
  g_xemfg = xemfg;
  g_log = log;
  g_card = ReadCard();
  const bool on = GetPrivateProfileIntW(L"HSF", L"MfgUnlock", 1, ini_path) != 0;
  if (g_card == Card::blackwell) g_pretend = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"HSF", L"PretendRtx40", 0, ini_path)), 0, 6);
  if (g_pretend == 4 || g_pretend == 5) {
    Keep("TEST: the RTX 50 as it is, with the RTX 40's motion program (PretendRtx40=" + std::to_string(g_pretend) + ")");
  } else if (g_pretend != 0) {
    if (StartPretending()) Keep("TEST: this RTX 50 tells the game and DLSS-G it is an RTX 40 (PretendRtx40=" + std::to_string(g_pretend) + ")");
    else {
      g_pretend = 0;
      Keep("TEST: PretendRtx40 is set but the driver's answer could not be changed");
    }
  }
  if (g_card != Card::ada && g_pretend == 0) {
    if (g_card == Card::mixed) Keep("off: more than one kind of NVIDIA card in this PC");
    return;
  }
  if (!on) {
    Keep("off (MfgUnlock=0)");
    return;
  }
  g_wanted = true;
  Keep("on: an RTX 40 gets 3x to 6x");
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
}

void Poll() {
  if (!g_started.load(std::memory_order_relaxed) || g_log == nullptr || !TryAcquireSRWLockExclusive(&g_lock)) return;
  std::vector<std::string> lines;
  lines.swap(g_lines);
  ReleaseSRWLockExclusive(&g_lock);
  for (const std::string& line : lines) g_log(line.c_str());
}

void Stop() {
  if (g_cookie != nullptr)
    if (const auto leave = reinterpret_cast<LONG(NTAPI*)(void*)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrUnregisterDllNotification"))) leave(g_cookie);
  g_cookie = nullptr;
  g_test_hooks.RemoveAll(nullptr);
}

Status Snapshot() {
  Status s;
  s.card = g_card;
  s.wanted = g_wanted;
  s.pretend = g_pretend != 0;
  s.stood_aside = g_stood_aside;
  s.files = g_files;
  s.gates = g_gates;
  s.motions = g_motions;
  return s;
}

}  // namespace hsf::unlock
