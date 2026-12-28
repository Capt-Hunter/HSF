// Where the player puts ANR FG (Apex Compute's frame generation): a folder named HSF_anr next to HSF.ini. HSF never ships or downloads those files. Any layout works,
// so ANR's own zip can be unpacked there as it is: the folder is searched for its nvngx_dlssg.dll, which needs the folders beside it (kernels, programs, ...).
// Win32 only, for both builds of the add-on and the helper.
#pragma once

#include <windows.h>

#include <string>

namespace hsf::anr {

constexpr const wchar_t* FOLDER = L"HSF_anr";

// One export only ANR's file has: its name and NVIDIA's are the same.
constexpr const char* OWN_EXPORT = "NRFG_PresentationControl";

namespace detail {
inline std::wstring Search(const std::wstring& folder, int depth) {
  const std::wstring here = folder + L"\\nvngx_dlssg.dll";
  // ANR's programs are in folders beside it; NVIDIA's file, put here by mistake, has none.
  if (GetFileAttributesW(here.c_str()) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW((folder + L"\\programs").c_str()) != INVALID_FILE_ATTRIBUTES) return here;
  if (depth == 0) return {};
  WIN32_FIND_DATAW entry{};
  const HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &entry);
  if (find == INVALID_HANDLE_VALUE) return {};
  std::wstring found;
  do {
    const std::wstring name = entry.cFileName;
    if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 && name != L"." && name != L"..")
      found = Search(folder + L"\\" + name, depth - 1);
  } while (found.empty() && FindNextFileW(find, &entry));
  FindClose(find);
  return found;
}
}  // namespace detail

// Full path of ANR's nvngx_dlssg.dll for the game whose HSF.ini is in `game_folder`, or empty. ANR's zip has it six folders down.
inline std::wstring Find(const std::wstring& game_folder) { return detail::Search(game_folder + L"\\" + FOLDER, 7); }

}  // namespace hsf::anr
