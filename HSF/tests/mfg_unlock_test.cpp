// The built-in MFG unlock (src/mfg_unlock.cpp) on every DLSS-G file this PC has: HSF's own, and the NVIDIA App's downloads. Each is mapped without running
// any of its code, its checks are opened and its motion program rewritten, and the result is read back. The rewritten program is also compiled for an
// RTX 40 by the driver, which can do that on any NVIDIA card. More files can be named on the command line.
#include "../src/mfg_unlock.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>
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

// The driver's CUDA, loaded by hand: compiles PTX for an RTX 40 (compute 8.9) whatever card this is. -1 = no driver here.
int CompileForRtx40(const std::string& ptx, std::string* error) {
  const HMODULE cuda = LoadLibraryW(L"nvcuda.dll");
  if (cuda == nullptr) return -1;
  const auto fn = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(cuda, name)); };
  const auto init = reinterpret_cast<int (*)(unsigned)>(fn("cuInit"));
  const auto device = reinterpret_cast<int (*)(int*, int)>(fn("cuDeviceGet"));
  const auto create = reinterpret_cast<int (*)(void**, unsigned, int)>(fn("cuCtxCreate_v2"));
  const auto link_create = reinterpret_cast<int (*)(unsigned, int*, void**, void**)>(fn("cuLinkCreate_v2"));
  const auto link_add = reinterpret_cast<int (*)(void*, int, void*, size_t, const char*, unsigned, int*, void**)>(fn("cuLinkAddData_v2"));
  const auto link_complete = reinterpret_cast<int (*)(void*, void**, size_t*)>(fn("cuLinkComplete"));
  if (!init || !device || !create || !link_create || !link_add || !link_complete) return -1;
  int dev = 0;
  static void* context = nullptr;
  if (context == nullptr && (init(0) != 0 || device(&dev, 0) != 0 || create(&context, 0, dev) != 0)) return -1;
  static char log[8192];
  log[0] = '\0';
  int options[] = {5, 6, 9};  // CU_JIT_ERROR_LOG_BUFFER, its size, CU_JIT_TARGET
  void* values[] = {log, reinterpret_cast<void*>(sizeof(log)), reinterpret_cast<void*>(size_t{89})};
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
  return (flags & 0xFF) == 89 || ((flags >> 8) & 0xFF) == 89 ? 1 : 0;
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
    const int compiled = CompileForRtx40(ptx, &error);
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
  Check(hsf::unlock::CardFromDeviceId(0x2204) == Card::older && hsf::unlock::CardFromDeviceId(0x1F08) == Card::older, "RTX 3090 and 2060 are older");
  using hsf::unlock::GateHit;
  Check(!hsf::unlock::GatesUsable({}) && !hsf::unlock::GatesUsable({{1, 5}}) && !hsf::unlock::GatesUsable({{1, 6}, {2, 6}}) &&
            !hsf::unlock::GatesUsable({{1, 5}, {2, 6}, {3, 6}, {4, 6}, {5, 6}}) && hsf::unlock::GatesUsable({{1, 6}, {2, 5}}), "only known sets of checks are used");

  std::vector<fs::path> files;
  for (int i = 1; i < argc; ++i) files.push_back(argv[i]);
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::error_code ignored;
  const fs::path repo = fs::path(exe).parent_path().parent_path().parent_path().parent_path();
  for (const wchar_t* folder : {L"Streamline SDK\\bin\\x64", L"Streamline SDK\\bin\\x64\\development", L"Nvidia Streamline"})
    if (const fs::path p = repo / folder / L"nvngx_dlssg.dll"; fs::exists(p, ignored)) files.push_back(p);
  for (const auto& entry : fs::recursive_directory_iterator(L"C:\\ProgramData\\NVIDIA\\NGX\\models\\dlssg", ignored))
    if (entry.path().extension() == L".bin") files.push_back(entry.path());
  Check(!files.empty(), std::to_string(files.size()) + " DLSS-G files on this PC");
  for (const fs::path& path : files) One(path);
  std::printf("\n%d failed\n", g_failed);
  return g_failed == 0 ? 0 : 1;
}
