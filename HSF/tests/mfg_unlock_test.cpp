// The built-in MFG unlock (src/mfg_unlock.cpp) on every DLSS-G file this PC has: HSF's own, and the NVIDIA App's downloads. Each is mapped without running
// any of its code, its checks are opened and its motion program rewritten, and the result is read back. The rewritten program is also compiled for an
// RTX 40 by the driver, which can do that on any NVIDIA card. Then each file is converted for an RTX 30 and an RTX 20, and every program in it is
// compiled for that card (-quick: only the first file's). More files can be named on the command line.
#include "../src/mfg_unlock.h"
#include "../third_party/mfgampereunlock/fatbin.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
int g_failed = 0;
void Check(bool ok, const std::string& what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) ++g_failed;
}

size_t Count(const std::string& text, const char* needle) {
  size_t n = 0;
  for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
  return n;
}

std::vector<uint8_t> Copy(HMODULE module) {
  const auto* base = reinterpret_cast<const uint8_t*>(module);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  std::vector<uint8_t> out(nt->OptionalHeader.SizeOfImage);
  size_t got = 0;
  for (size_t at = 0; at < out.size(); at += 4096) {
    SIZE_T one = 0;
    ReadProcessMemory(GetCurrentProcess(), base + at, out.data() + at, std::min<size_t>(4096, out.size() - at), &one);
    got += one;
  }
  return out;
}

// The driver's CUDA, loaded by hand: compiles PTX for a shader model (89 = RTX 40) whatever card this is. -1 = no driver here.
int Compile(const std::string& ptx, uint32_t sm, std::string* error) {
  const HMODULE cuda = LoadLibraryW(L"nvcuda.dll");
  if (cuda == nullptr) return -1;
  const auto fn = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(cuda, name)); };
  const auto init = reinterpret_cast<int (*)(unsigned)>(fn("cuInit"));
  const auto device = reinterpret_cast<int (*)(int*, int)>(fn("cuDeviceGet"));
  const auto create = reinterpret_cast<int (*)(void**, unsigned, int)>(fn("cuCtxCreate_v2"));
  const auto link_create = reinterpret_cast<int (*)(unsigned, int*, void**, void**)>(fn("cuLinkCreate_v2"));
  const auto link_add = reinterpret_cast<int (*)(void*, int, void*, size_t, const char*, unsigned, int*, void**)>(fn("cuLinkAddData_v2"));
  const auto link_destroy = reinterpret_cast<int (*)(void*)>(fn("cuLinkDestroy"));
  const auto link_complete = reinterpret_cast<int (*)(void*, void**, size_t*)>(fn("cuLinkComplete"));
  if (!init || !device || !create || !link_create || !link_add || !link_complete || !link_destroy) return -1;
  int dev = 0;
  static void* context = nullptr;
  if (context == nullptr && (init(0) != 0 || device(&dev, 0) != 0 || create(&context, 0, dev) != 0)) return -1;
  static char log[8192];
  log[0] = '\0';
  int options[] = {5, 6, 9};  // CU_JIT_ERROR_LOG_BUFFER, its size, CU_JIT_TARGET
  void* values[] = {log, reinterpret_cast<void*>(sizeof(log)), reinterpret_cast<void*>(size_t{sm})};
  void* link = nullptr;
  int result = link_create(3, options, values, &link);
  if (result == 0) result = link_add(link, 1, const_cast<char*>(ptx.c_str()), ptx.size() + 1, "motion", 0, nullptr, nullptr);  // 1 = PTX
  void* cubin = nullptr;
  size_t bytes = 0;
  if (result == 0) result = link_complete(link, &cubin, &bytes);
  *error = "result " + std::to_string(result) + " " + log;
  if (result != 0 || bytes < 64) return 0;
  // A cubin is an ELF file; the low flag bytes hold the architecture it was made for (89, or 0x59 in newer layouts' second byte).
  uint32_t flags = 0;
  std::memcpy(&flags, static_cast<const uint8_t*>(cubin) + 48, 4);
  char text[64];
  std::snprintf(text, sizeof(text), "%zu bytes, ELF flags 0x%x", bytes, flags);
  *error = text;
  link_destroy(link);
  return (flags & 0xFF) == sm || ((flags >> 8) & 0xFF) == sm ? 1 : 0;
}

// CUDA's own loader on a fatbin in memory. 0 = loaded, -1 = no driver here, else its error.
int Load(HMODULE, const uint8_t* fatbin, const mfgunlock::fatbin::Entry&) {
  const HMODULE cuda = LoadLibraryW(L"nvcuda.dll");
  if (cuda == nullptr) return -1;
  const auto load = reinterpret_cast<int (*)(void**, const void*)>(reinterpret_cast<void*>(GetProcAddress(cuda, "cuModuleLoadData")));
  const auto unload = reinterpret_cast<int (*)(void*)>(reinterpret_cast<void*>(GetProcAddress(cuda, "cuModuleUnload")));
  if (load == nullptr || unload == nullptr) return -1;
  void* loaded = nullptr;
  const int result = load(&loaded, fatbin);
  if (result == 0) unload(loaded);
  return result;
}

// The whole file made into one an RTX 30 (86) or RTX 20 (75) can run.
void Convert(const fs::path& path, uint32_t sm, bool compile) {
  const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
  if (module == nullptr) return Check(false, "could not be mapped again");
  const std::string card = sm == 86 ? "RTX 30" : "RTX 20";
  std::string why;
  const ULONGLONG start = GetTickCount64();
  const int done = hsf::unlock::ConvertForTest(module, sm, &why);
  // An old file's motion program is unknown: the rest still has to work (2x).
  const bool old_file = why.find("motion: its motion program was not found") != std::string::npos;
  Check(done > 0 || (done == 0 && old_file), card + ": " + why + ", " + std::to_string(GetTickCount64() - start) + " ms");
  const std::vector<uint8_t> image = Copy(module);
  // The motion program is in memory of its own: a fatbin outside the file that a pointer in the file leads to.
  if (done > 0) {
    const auto base = reinterpret_cast<uint64_t>(module);
    std::string motion;
    for (size_t at = 0; at + 8 <= image.size() && motion.empty(); at += 8) {
      const uint64_t to = mfgunlock::fatbin::ReadU64(image.data() + at);
      if (to < 0x10000 || to >= 0x7FFFFFFF0000ull || (to & 0xFFF) != 0 || (to >= base && to < base + image.size())) continue;
      unsigned char head[16] = {};
      SIZE_T got = 0;
      if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(to), head, 16, &got) || mfgunlock::fatbin::ReadU32(head) != mfgunlock::fatbin::kMagic) continue;
      const std::span<const unsigned char> fat(reinterpret_cast<const unsigned char*>(to), static_cast<size_t>(mfgunlock::fatbin::ReadU64(head + 8)) + 16);
      std::vector<mfgunlock::fatbin::Entry> entries;
      size_t end = 0;
      std::vector<unsigned char> raw;
      if (!mfgunlock::fatbin::Parse(fat, entries, end) || entries.size() != 1 || entries[0].architecture != sm || !mfgunlock::fatbin::DecodePtx(fat, entries[0], raw)) break;
      if (std::find(raw.begin(), raw.end(), 0) != raw.end()) motion = reinterpret_cast<const char*>(raw.data());
    }
    std::string error;
    const int result = motion.empty() ? 0 : Compile(motion, sm, &error);
    Check(result != 0, card + ": the driver compiles the motion program: " + error);
  }
  size_t programs = 0, wrong = 0, compiled = 0, failed = 0, not_loaded = 0;
  std::string first;
  for (size_t at = 0; at + 80 <= image.size(); at += 4) {
    if (mfgunlock::fatbin::ReadU32(image.data() + at) != mfgunlock::fatbin::kMagic) continue;
    std::vector<mfgunlock::fatbin::Entry> entries;
    size_t end = 0;
    if (!mfgunlock::fatbin::Parse({image.data() + at, std::min(image.size() - at, mfgunlock::fatbin::kMaxFatbinBytes)}, entries, end)) continue;
    ++programs;
    std::vector<unsigned char> raw;
    if (entries.size() != 1 || entries[0].kind != 1 || entries[0].architecture != sm ||
        !mfgunlock::fatbin::DecodePtx({image.data() + at, end}, entries[0], raw)) {
      ++wrong;
      continue;
    }
    if (!compile) continue;
    raw.push_back(0);
    std::string error;
    const int result = Compile(reinterpret_cast<const char*>(raw.data()), sm, &error);
    if (result == 1) ++compiled;
    // And as DLSS-G loads it: the whole fatbin, on this PC's card. An RTX 50 runs RTX 30 and 20 code too.
    const int in = Load(module, image.data() + at, entries[0]);
    if (in != 0 && in != -1) {
      ++not_loaded;
      std::printf("     %s: the program at 0x%zx (%zu bytes, packed %zu, flags 0x%llx) does not load here: error %d\n", card.c_str(), at, raw.size(), entries[0].compressed_bytes,
                  static_cast<unsigned long long>(entries[0].flags), in);
    }
    if (result == 0 && ++failed == 1) first = error;
  }
  Check(programs > 0 && wrong == 0, card + ": " + std::to_string(programs) + " programs, each the only one in its place and for that card");
  if (compile) Check(failed == 0, card + ": the driver compiles " + std::to_string(compiled) + " of them, " + std::to_string(failed) + " refused " + first);
  if (compile) Check(not_loaded == 0, card + ": all load on this card, " + std::to_string(not_loaded) + " refused");
  FreeLibrary(module);
}

void One(const fs::path& path) {
  std::printf("\n%ls\n", path.c_str());
  const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
  if (module == nullptr) return Check(false, "could not be mapped: " + std::to_string(GetLastError()));
  const std::vector<uint8_t> before = Copy(module);
  const auto hits = hsf::unlock::FindGates(module);
  Check(hsf::unlock::GatesUsable(hits), std::to_string(hits.size()) + " checks for an RTX 50 found");
  std::string why;
  Check(hsf::unlock::OpenGates(module, &why), why);
  Check(hsf::unlock::FindGates(module).empty(), "no check for an RTX 50 left");
  const bool again = hsf::unlock::OpenGates(module, &why);
  Check(!again, "a second unlock does nothing: " + why);
  const std::vector<uint8_t> opened = Copy(module);
  size_t changed = 0;
  for (size_t i = 0; i < before.size(); ++i) changed += before[i] != opened[i];
  Check(changed == hits.size(), std::to_string(changed) + " bytes changed, one for each check");

  const bool fixed = hsf::unlock::FixMotion(module, true, &why);
  // 310.3 (the one with four checks) has an older motion program HSF does not know: such a file must be left as it was.
  if (!fixed && hits.size() == 4) {
    Check(Copy(module) == opened, "an old file: " + why + ", and nothing was changed");
    FreeLibrary(module);
    return;
  }
  Check(fixed, why);
  const std::vector<uint8_t> after = Copy(module);
  const auto base = reinterpret_cast<uint64_t>(module);
  const uint8_t* made = nullptr;
  size_t slots = 0, other = 0;
  for (size_t i = 0; i + 8 <= after.size(); i += 8) {
    uint64_t was = 0, is = 0;
    std::memcpy(&was, opened.data() + i, 8);
    std::memcpy(&is, after.data() + i, 8);
    if (was == is) continue;
    if (was >= base && was < base + after.size() && (is < base || is >= base + after.size())) {
      if (made == nullptr) made = reinterpret_cast<const uint8_t*>(is);
      if (reinterpret_cast<const uint8_t*>(is) == made) ++slots;
      else ++other;
    } else {
      ++other;
    }
  }
  Check(slots > 0 && other == 0, std::to_string(slots) + " pointers lead to the new program, nothing else changed");
  if (made != nullptr) {
    uint64_t whole = 0;
    std::memcpy(&whole, made + 8, 8);
    const std::string bytes(reinterpret_cast<const char*>(made), static_cast<size_t>(whole) + 16);
    const size_t start = bytes.find("//\r\n"), start2 = start == std::string::npos ? bytes.find(".version") : start;
    Check(start2 != std::string::npos, "the new program is plain text");
    const std::string ptx = start2 == std::string::npos ? "" : std::string(bytes.c_str() + start2);
    Check(Count(ptx, ", %f136;") >= 52 && Count(ptx, ", %f134;") >= 52, "half of its multiplies go back, half on: " + std::to_string(Count(ptx, ", %f136;")) + " and " + std::to_string(Count(ptx, ", %f134;")));
    size_t left = 0;
    for (size_t at = ptx.find("0f3F000000;"); at != std::string::npos; at = ptx.find("0f3F000000;", at + 1)) left += ptx.compare(ptx.rfind('\n', at) + 1, 12, "mul.ftz.f32 ") == 0;
    Check(left == 0, "no fixed halfway multiply left");
    std::string error;
    const int compiled = Compile(ptx, 89, &error);
    if (compiled < 0) std::printf("skip no NVIDIA driver to compile it with\n");
    else Check(compiled == 1, "the driver compiles it for an RTX 40: " + error);
  }
  FreeLibrary(module);
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  using hsf::unlock::Card;
  Check(hsf::unlock::CardFromDeviceId(0x2684) == Card::ada && hsf::unlock::CardFromDeviceId(0x2882) == Card::ada, "RTX 4090 and 4060 are RTX 40");
  Check(hsf::unlock::CardFromDeviceId(0x2C02) == Card::blackwell && hsf::unlock::CardFromDeviceId(0x2B85) == Card::blackwell, "RTX 5080 and 5090 are RTX 50");
  Check(hsf::unlock::CardFromDeviceId(0x2204) == Card::ampere && hsf::unlock::CardFromDeviceId(0x2489) == Card::ampere, "RTX 3090 and 3060 Ti are RTX 30");
  Check(hsf::unlock::CardFromDeviceId(0x1E04) == Card::turing && hsf::unlock::CardFromDeviceId(0x1F08) == Card::turing, "RTX 2080 Ti and 2060 are RTX 20");
  Check(hsf::unlock::CardFromDeviceId(0x2184) == Card::older && hsf::unlock::CardFromDeviceId(0x1F82) == Card::older && hsf::unlock::CardFromDeviceId(0x1B80) == Card::older,
        "GTX 1660, 1650 and 1080 are older");
  using hsf::unlock::GateHit;
  Check(!hsf::unlock::GatesUsable({}) && !hsf::unlock::GatesUsable({{1, 5}}) && !hsf::unlock::GatesUsable({{1, 6}, {2, 6}}) &&
            !hsf::unlock::GatesUsable({{1, 5}, {2, 6}, {3, 6}, {4, 6}, {5, 6}}) && hsf::unlock::GatesUsable({{1, 6}, {2, 5}}), "only known sets of checks are used");
  {
    std::string why;
    uint8_t tiny[4] = {};
    const HMODULE bogus = reinterpret_cast<HMODULE>(tiny);
    Check(hsf::unlock::FindGates(nullptr).empty() && hsf::unlock::FindGates(bogus).empty() && !hsf::unlock::OpenGates(nullptr, &why) &&
              !hsf::unlock::FixMotion(bogus, true, &why),
          "null and malformed images rejected safely");
  }

  std::vector<fs::path> files;
  bool quick = false;
  for (int i = 1; i < argc; ++i) {
    if (std::wcscmp(argv[i], L"-quick") == 0) quick = true;
    else files.push_back(argv[i]);
  }
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::error_code ignored;
  const fs::path repo = fs::path(exe).parent_path().parent_path().parent_path().parent_path();
  for (const wchar_t* folder : {L"Streamline SDK\\bin\\x64", L"Streamline SDK\\bin\\x64\\development", L"Nvidia Streamline"})
    if (const fs::path p = repo / folder / L"nvngx_dlssg.dll"; fs::exists(p, ignored)) files.push_back(p);
  for (const auto& entry : fs::recursive_directory_iterator(L"C:\\ProgramData\\NVIDIA\\NGX\\models\\dlssg", ignored))
    if (entry.path().extension() == L".bin") files.push_back(entry.path());
  Check(!files.empty(), std::to_string(files.size()) + " DLSS-G files on this PC");
  for (const fs::path& path : files) {
    One(path);
    for (const uint32_t sm : {86u, 75u}) Convert(path, sm, !quick || path == files.front());
  }
  std::printf("\n%d failed\n", g_failed);
  return g_failed == 0 ? 0 : 1;
}
