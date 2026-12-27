// A test add-on for tests\d3d12_scene.cpp (build\x64\shown.addon64, never part of a release): saves what really reaches the screen, generated pictures too, after every
// other add-on is done with it. From the SHOWN_FROM-th picture on, SHOWN_COUNT pictures in a row go to <its folder>\shown_00.bmp, shown_01.bmp and so on.
// SHOWN_TIMES=6,12,18 in place of SHOWN_FROM: that many seconds after the first picture, SHOWN_COUNT pictures each time, as shown_0_00.bmp, shown_1_00.bmp and so on.
#include <reshade.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

HMODULE g_module = nullptr;

int Env(const char* name, int otherwise) {
  char text[16] = "";
  return GetEnvironmentVariableA(name, text, sizeof(text)) != 0 ? std::atoi(text) : otherwise;
}

void OnPresent(reshade::api::effect_runtime* runtime) {
  static const int from = Env("SHOWN_FROM", 300), count = Env("SHOWN_COUNT", 8);
  static std::vector<std::vector<uint8_t>> pictures;
  static int seen = 0;
  static bool saved = false;
  static int set = -1;  // SHOWN_TIMES: which of them, or -1 for SHOWN_FROM
  static std::vector<int> times;
  static const ULONGLONG start = [] {
    char text[128] = "";
    if (GetEnvironmentVariableA("SHOWN_TIMES", text, sizeof(text)) != 0)
      for (const char* at = text; *at != '\0'; at += std::strcspn(at, ","), at += *at == ',') times.push_back(std::atoi(at));
    if (!times.empty()) set = 0;
    return GetTickCount64();
  }();
  if (set >= 0) {
    if (set >= static_cast<int>(times.size()) || GetTickCount64() - start < static_cast<ULONGLONG>(times[set]) * 1000) return;
  } else if (saved || ++seen < from) {
    return;
  }
  uint32_t w = 0, h = 0;
  runtime->get_screenshot_width_and_height(&w, &h);
  // Kept in memory until all are there: writing a file in between would change the timing.
  if (static_cast<int>(pictures.size()) < count) {
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    if (runtime->capture_screenshot(pixels.data())) pictures.push_back(std::move(pixels));
    return;
  }
  saved = true;
  wchar_t path[MAX_PATH] = L"";
  GetModuleFileNameW(g_module, path, MAX_PATH);
  std::wstring folder = path;
  folder.resize(folder.find_last_of(L'\\') + 1);
  for (size_t n = 0; n < pictures.size(); ++n) {
    std::vector<uint8_t>& p = pictures[n];
    for (size_t i = 0; i < p.size(); i += 4) std::swap(p[i], p[i + 2]);
    wchar_t name[32];
    if (set >= 0) swprintf_s(name, L"shown_%d_%02u.bmp", set, static_cast<unsigned>(n));
    else swprintf_s(name, L"shown_%02u.bmp", static_cast<unsigned>(n));
    FILE* file = nullptr;
    if (_wfopen_s(&file, (folder + name).c_str(), L"wb") != 0 || file == nullptr) return;
    const BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(54 + p.size()), 0, 0, 54};
    const BITMAPINFOHEADER ih{40, static_cast<LONG>(w), -static_cast<LONG>(h), 1, 32, BI_RGB, static_cast<DWORD>(p.size()), 0, 0, 0, 0};
    std::fwrite(&fh, 1, sizeof(fh), file);
    std::fwrite(&ih, 1, sizeof(ih), file);
    std::fwrite(p.data(), 1, p.size(), file);
    std::fclose(file);
  }
  pictures.clear();
  if (set >= 0) ++set;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_module = module;
    if (!reshade::register_addon(module)) return FALSE;
    reshade::register_event<reshade::addon_event::reshade_present>(OnPresent);
  } else if (reason == DLL_PROCESS_DETACH) {
    reshade::unregister_addon(module);
  }
  return TRUE;
}
