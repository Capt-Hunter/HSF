// Offline check of where XeMFG's 54 programs come from (src/xmx_model.cpp), no game needed: build\x64\xmx_programs_test.exe <file>...
// libxess_fg.dll: loaded, and the 54 programs are made from it as in a game, with no other mod; a damaged change list must be refused.
// Any other file (renodx-mfgunlock.addon64, MFGUnlocker.dll) is read exactly as FindPrograms reads it.
// PASS when all 54 programs are there. The files are the user's own: none is in the repo.
#include "../src/xmx_model.cpp"

#include <cstdio>

using namespace hsf::xmx::model;

// Change lists cut short or with a wrong number must throw, never read or write past an end.
bool RefusesDamage() {
  const Bytes from(4096, 0x5A);
  for (const auto& row : kChangeTable) {
    for (uint32_t size = 0; size < row.size; ++size) {
      const Bytes cut(kChangeBytes + row.at, kChangeBytes + row.at + size);
      try {
        ApplyChanges(from, cut.data(), cut.size());
        return false;
      } catch (const std::exception&) {
      }
    }
  }
  return true;
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) {
    std::printf("usage: xmx_programs_test <mod file>...\n");
    return 2;
  }
  int failures = 0;
  for (int i = 1; i < argc; ++i) {
    Bytes file;
    std::string why;
    Programs programs;
    const DWORD start = GetTickCount();
    try {
      if (wcsstr(argv[i], L"libxess_fg") != nullptr) {
        const HMODULE fg = LoadLibraryExW(argv[i], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (fg == nullptr) throw std::runtime_error("cannot load it");
        programs = MakePrograms(fg);
        if (!RefusesDamage()) throw std::runtime_error("a damaged change list was taken");
      } else if (!ReadFileBytes(argv[i], file)) why = "cannot read the file";
      else programs = ProgramsFrom(file, why);
    } catch (const std::exception& e) {
      why = e.what();
    }
    const bool ok = programs.size() == kProgramCount && why.empty();
    std::printf("%s %ls: %zu programs, %lu ms%s%s\n", ok ? "PASS" : "FAIL", argv[i], programs.size(), GetTickCount() - start, why.empty() ? "" : ", ",
                why.c_str());
    failures += ok ? 0 : 1;
  }
  return failures == 0 ? 0 : 1;
}
