// See sl_bring.h. Streamline is loaded by hand and its calls looked up by name, so the add-on keeps loading in games and folders that have none.
#include "sl_bring.h"
#include "hsf_log.h"
#include "version.h"
#include "xmx.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <intrin.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <wrl/client.h>

#include <share.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "anr.h"
#include "anr_pace.h"
#include "compose.h"
#include "debug_view.h"
#include "depth_fit.h"
#include "fp16_swap.h"
#include "frame_checks.h"
#include "hook_patch.h"
#include "nvof_flow.h"
#include "safe_read.h"

namespace hsf::slbring {
namespace {

using Microsoft::WRL::ComPtr;

// Places in the factory's method table. IDXGIFactory and IDXGIFactory2 are fixed by COM.
constexpr int SLOT_CREATE_SWAP_CHAIN = 10;
constexpr int SLOT_CREATE_FOR_HWND = 15;
// The same for the swap chain's Present and Present1.
constexpr int SLOT_PRESENT = 8;
constexpr int SLOT_PRESENT1 = 22;
const sl::ViewportHandle VIEWPORT{0};

using CreateFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

std::wstring g_folder;

HMODULE g_interposer = nullptr;
CreateFactory2Fn g_sl_create_factory = nullptr;
PFun_slSetD3DDevice* g_sl_set_device = nullptr;
PFun_slIsFeatureLoaded* g_sl_is_loaded = nullptr;
PFun_slIsFeatureSupported* g_sl_is_supported = nullptr;
PFun_slGetFeatureFunction* g_sl_get_function = nullptr;
PFun_slDLSSGGetState* g_sl_dlssg_state = nullptr;
PFun_slGetNewFrameToken* g_sl_new_token = nullptr;
PFun_slSetTagForFrame* g_sl_tag = nullptr;
PFun_slSetConstants* g_sl_constants = nullptr;
PFun_slDLSSGSetOptions* g_sl_dlssg_options = nullptr;
PFun_slReflexSetOptions* g_sl_reflex_options = nullptr;
PFun_slReflexSleep* g_sl_reflex_sleep = nullptr;
PFun_slReflexGetState* g_sl_reflex_state = nullptr;
PFun_slPCLSetMarker* g_sl_marker = nullptr;
PFun_slUpgradeInterface* g_sl_upgrade = nullptr;
PFun_slShutdown* g_sl_shutdown = nullptr;
StartOptions g_start_options;

std::atomic<bool> g_tried{false};
std::atomic<bool> g_up{false};
std::atomic<bool> g_sl_started{false};  // slInit worked in this process, here or in an earlier load of HSF
std::atomic<bool> g_shut{false};        // shut down for the exit: nothing more goes to Streamline
std::atomic<int> g_init_failed{0};      // what slInit answered when it failed in this process (InitFailed), 0 while it has not
std::atomic<ID3D12Device*> g_device{nullptr};
ID3D12Device* g_device_set = nullptr;  // the one Streamline was told about
SRWLOCK g_create_lock = SRWLOCK_INIT;
bool g_decide_pending = false;  // under g_create_lock: StartOptions.decide has not been asked yet, and Streamline is not started
IDXGIFactory2* g_sl_factory = nullptr;
constexpr GUID SKID_SWAP_CHAIN_COLOR_SPACE = {0x18b57e4, 0x1493, 0x4953, {0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x5, 0xe5}};
constexpr GUID SL_OBJECT = {0xADEC44E2, 0x61F0, 0x45C3, {0xAD, 0x9F, 0x1B, 0x37, 0x37, 0x92, 0x84, 0xFF}};

// Two places to catch swap chain creation, when a wrapper such as ReShade's sits over DXGI. The order the game ends up with is ReShade, then Streamline, then DXGI. So ReShade presents once per
// real frame and its effects run before Streamline takes the frame, which is what lets this frame's optical flow reach DLSS-G; with Streamline on top, ReShade would see generated frames as
// well and its effects would run after the frame had gone. Under a wrapper: game -> g_table (remembers the game's queue) -> wrapper -> g_native_table (makes the swap chain through Streamline's
// factory) -> Streamline -> g_table, whose wrapper is skipped this time -> DXGI. With no wrapper only g_table is written and it does the second job.
void** g_table = nullptr;
CreateSwapChainFn g_real_create = nullptr;
CreateForHwndFn g_real_for_hwnd = nullptr;
void** g_native_table = nullptr;
CreateSwapChainFn g_native_create = nullptr;
CreateForHwndFn g_native_for_hwnd = nullptr;
thread_local bool t_inside = false;  // inside Streamline's factory: its call down must reach DXGI
thread_local IUnknown* t_game_queue = nullptr;  // what the game passed, before the wrapper unwrapped it: Streamline needs the game's own queue and device
thread_local IUnknown* t_native_factory = nullptr;
thread_local bool t_left_to_game = false;  // the swap chain just made did not go through Streamline

void** g_present_table = nullptr;
PresentFn g_real_present = nullptr;
Present1Fn g_real_present1 = nullptr;
std::atomic<void*> g_game_swap_chain{nullptr};
UINT g_back_buffers = 3;
// The swap chain DXGI made for Streamline, under Streamline's own: DLSS-G presents on it, so its colour space is what the screen shows. Not held: it lives as long as
// the game's, and is only used while the game presents.
std::atomic<IUnknown*> g_native_swap_chain{nullptr};
// Streamline's swap chain and the queue the game made it with, for the FP16 conversion (fp16_swap.h). Not held, as above.
IUnknown* g_made_swap_chain = nullptr;
IUnknown* g_made_queue = nullptr;
// The game's colour space (DXGI_COLOR_SPACE_TYPE) from FrameFeed, and what CheckColourSpace last logged for g_native_swap_chain. UINT32_MAX: none yet.
std::atomic<uint32_t> g_game_space{UINT32_MAX};
IUnknown* g_space_on = nullptr;
uint32_t g_space_set = UINT32_MAX;
uint32_t g_space_has = UINT32_MAX;
// The swap chain is FP16 (scRGB), which DLSS-G does not take.
std::atomic<bool> g_fp16{false};

std::atomic<uint32_t> g_swap_chains{0}, g_failed{0};
std::atomic<int> g_plugin_loaded{-1}, g_supported{-1}, g_status{-1};
std::atomic<uint32_t> g_max_frames{0};
uint64_t g_next_report = 0, g_next_ask = 0;
uint64_t g_new_count_at = 0;  // when the frame count last changed while generating, 0 = never
std::atomic<uint32_t> g_flip_queue_waits{0};
std::atomic<uint32_t> g_presented{0}, g_fed{0};
std::atomic<uint64_t> g_presented_total{0}, g_fed_total{0};  // for the menu's DLSS finder, never reset
std::atomic<bool> g_generating{false};
std::atomic<uint32_t> g_shown_per_real{0};
std::atomic<uint32_t> g_cap_fps{0};
std::atomic<bool> g_boost{false}, g_sleep_on{true};

void Line(const char* format, ...) {
  char text[1024];
  va_list args;
  va_start(args, format);
  vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  // HSF.log, written at once (readable while the game runs, or is hung). The thread id tells the game's threads apart.
  hsflog::Writef(hsflog::STREAMLINE, "[%5lu] %s", GetCurrentThreadId(), text);
}

void SlLogLine(sl::LogType type, const char* message) {
  // Streamline's errors and warnings say why a feature will not run, and they do not come back in its results. The rest goes to its own log in the folder.
  if (type == sl::LogType::eInfo) return;
  std::string text = message != nullptr ? message : "";
  // This one can come with every frame. The first few show it happens, then one in a thousand shows it goes on.
  if (text.find("no flip-queue slot freed") != std::string::npos) {
    const uint32_t count = g_flip_queue_waits.fetch_add(1) + 1;
    if (count > 5 && count % 1000 != 0) return;
    text = "#" + std::to_string(count) + " " + text;
  }
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  Line("Streamline %s: %s", type == sl::LogType::eError ? "error" : "warning", text.c_str());
}

template <typename T>
bool Lookup(T*& out, const char* name) {
  out = reinterpret_cast<T*>(GetProcAddress(g_interposer, name));
  if (out == nullptr) Line("sl.interposer.dll has no %s", name);
  return out != nullptr;
}

// The folder of the game's own nvngx_dlss.dll, for games that call DLSS through NGX themselves. Streamline starts NGX (sl.common, for DLSS-G) with only
// the plugin folders it was given as the place to look for NGX's feature DLLs, and it starts it before the game does. When the game then asks whether DLSS can
// run, NGX looks only in those folders, finds no nvngx_dlss.dll, and the game hides DLSS from its menu (Lies of P, Unreal's DLSS plugin). So the game's folder
// goes in the list too, after HSF's, and its DLSS stays. HSF.ini's SlNgxPath wins; then a copy already loaded in the game; otherwise a bounded search from the
// game's root (the exe folder, or for Unreal the folder above <Project>\Binaries\Win64 that holds Engine). HSF_streamline itself is skipped. The search's
// answer goes into SlNgxPath, so it runs once per game: a folder, or "none:<the exe's write time>" when there is no copy, searched again after a game update.
void SaveNgxPath(const std::wstring& value) {
  if (!g_start_options.ini_path.empty()) WritePrivateProfileStringW(L"HSF", L"SlNgxPath", value.c_str(), g_start_options.ini_path.c_str());
}

std::wstring FindGameDlssFolder() {
  namespace fs = std::filesystem;
  std::error_code ec;
  wchar_t exe[MAX_PATH] = L"";
  if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return {};
  wchar_t stamp[32] = L"none:0";
  WIN32_FILE_ATTRIBUTE_DATA exe_data{};
  if (GetFileAttributesExW(exe, GetFileExInfoStandard, &exe_data))
    swprintf_s(stamp, L"none:%08lx%08lx", exe_data.ftLastWriteTime.dwHighDateTime, exe_data.ftLastWriteTime.dwLowDateTime);
  const std::wstring& saved = g_start_options.ngx_path;
  if (saved == stamp) {
    Line("no game DLSS to keep (searched at an earlier start; searched again once the game's exe changes)");
    return {};
  }
  if (!saved.empty() && saved.rfind(L"none:", 0) != 0) {
    if (fs::exists(fs::path(saved) / L"nvngx_dlss.dll", ec)) return saved;
    Line("SlNgxPath has no nvngx_dlss.dll: %ls", saved.c_str());
  }
  // The game has its DLSS loaded already: that copy is the one it uses.
  if (const HMODULE loaded = GetModuleHandleW(L"nvngx_dlss.dll")) {
    wchar_t path[MAX_PATH] = L"";
    if (GetModuleFileNameW(loaded, path, MAX_PATH) != 0) {
      const std::wstring folder = fs::path(path).parent_path().wstring();
      if (_wcsicmp(fs::path(folder).filename().c_str(), L"HSF_streamline") != 0) {
        SaveNgxPath(folder);
        return folder;
      }
    }
  }
  // The exe folder. Only for Unreal's own layout (<root>\<Project>\Binaries\<platform>\game.exe, with the engine in <root>\Engine) the game's root instead.
  // Nothing else climbs: a folder that just happens to hold one named Engine (a store library with a game installed as "Engine") would make the search
  // cover other games and could find their copy.
  fs::path root = fs::path(exe).parent_path();
  const fs::path binaries = root.parent_path();
  if (_wcsicmp(binaries.filename().c_str(), L"Binaries") == 0 && binaries.has_parent_path() && binaries.parent_path().has_parent_path()) {
    const fs::path game_root = binaries.parent_path().parent_path();
    if (game_root != game_root.root_path() &&
        (fs::is_directory(game_root / L"Engine" / L"Binaries", ec) || fs::is_directory(game_root / L"Engine" / L"Plugins", ec)))
      root = game_root;
  }
  // Every copy is listed in the log; with more than one, the newest file is taken (an older one is likelier a leftover).
  int seen = 0, found = 0;
  bool complete = true;
  fs::path best;
  fs::file_time_type best_time{};
  for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (++seen > 60000) {
      complete = false;
      break;
    }
    const fs::path& path = it->path();
    if (it->is_directory(ec)) {
      if (it.depth() >= 9 || _wcsicmp(path.filename().c_str(), L"HSF_streamline") == 0) it.disable_recursion_pending();
      continue;
    }
    if (_wcsicmp(path.filename().c_str(), L"nvngx_dlss.dll") != 0) continue;
    ++found;
    const fs::file_time_type time = fs::last_write_time(path, ec);
    Line("the game's DLSS: found %ls", path.c_str());
    if (best.empty() || time > best_time) {
      best = path.parent_path();
      best_time = time;
    }
  }
  if (ec) complete = false;
  if (found > 1) Line("the game's DLSS: %d copies, the newest is used: %ls", found, best.c_str());
  // A search cut short by the entry limit or an error says nothing about "none", so that is not saved.
  if (!best.empty()) SaveNgxPath(best.wstring());
  else if (complete) SaveNgxPath(stamp);
  return best.wstring();
}

// slInit behind HSF's own guard. Streamline catches most crashes inside itself and answers eErrorExceptionHandler; one it lets through stops here, not in the game.
sl::Result GuardedInit(PFun_slInit* init, const sl::Preferences& pref) {
  __try {
    return init(pref, sl::kSDKVersion);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return sl::Result::eErrorExceptionHandler;
  }
}

// slShutdown on a copy whose slInit failed half-way, guarded the same way.
sl::Result GuardedShutdown() {
  __try {
    return g_sl_shutdown();
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return sl::Result::eErrorExceptionHandler;
  }
}

bool StartStreamline() {
  const std::wstring dll = g_folder + L"\\sl.interposer.dll";
  g_interposer = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (g_interposer == nullptr) {
    Line("Streamline not found: %ls (error %lu)", dll.c_str(), GetLastError());
    return false;
  }
  PFun_slInit* init = nullptr;
  g_sl_shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(g_interposer, "slShutdown"));
  g_sl_create_factory = reinterpret_cast<CreateFactory2Fn>(GetProcAddress(g_interposer, "CreateDXGIFactory2"));
  if (!Lookup(init, "slInit") || !Lookup(g_sl_set_device, "slSetD3DDevice") || !Lookup(g_sl_is_loaded, "slIsFeatureLoaded") || !Lookup(g_sl_is_supported, "slIsFeatureSupported") ||
      !Lookup(g_sl_get_function, "slGetFeatureFunction") || !Lookup(g_sl_new_token, "slGetNewFrameToken") || !Lookup(g_sl_tag, "slSetTagForFrame") || !Lookup(g_sl_constants, "slSetConstants") ||
      !Lookup(g_sl_upgrade, "slUpgradeInterface") || g_sl_create_factory == nullptr) {
    return false;
  }
  const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
  // HSF's folder first (DLSS-G comes from there), then the game's own DLSS folder so its DLSS stays (see FindGameDlssFolder)
  static std::wstring game_dlss;
  game_dlss = FindGameDlssFolder();
  const wchar_t* paths[] = {g_folder.c_str(), game_dlss.c_str()};
  Line("NGX paths for Streamline: %ls%ls%ls", g_folder.c_str(), game_dlss.empty() ? L"" : L" + the game's DLSS in ", game_dlss.c_str());
  sl::Preferences pref{};
  pref.showConsole = false;
  pref.logLevel = sl::LogLevel::eDefault;
  pref.pathsToPlugins = paths;
  pref.numPathsToPlugins = game_dlss.empty() ? 1u : 2u;
  pref.pathToLogsAndData = g_folder.c_str();
  pref.logMessageCallback = SlLogLine;
  if (!g_start_options.log) {
    // Jusant's crash dumps end in a thread of sl.interposer.dll holding a log line's time stamp, on an uncaught C++ exception.
    pref.logLevel = sl::LogLevel::eOff;
    pref.pathToLogsAndData = nullptr;
    pref.logMessageCallback = nullptr;
  }
  pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
  if (g_start_options.factory_proxy) pref.flags |= sl::PreferenceFlags::eUseDXGIFactoryProxy;
  if (g_start_options.manual_hooking) pref.flags |= sl::PreferenceFlags::eUseManualHooking;
  Line("Streamline options: log %d, factory proxy %d, manual hooking %d", g_start_options.log ? 1 : 0, g_start_options.factory_proxy ? 1 : 0, g_start_options.manual_hooking ? 1 : 0);
  pref.featuresToLoad = features;
  pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(features));
  pref.engine = sl::EngineType::eCustom;
  pref.engineVersion = "1.0";
  pref.projectId = "4f1c2a7e-9b3d-4e8a-a1c6-5d2e7f9b0c13";  // made-up, as for the helper
  pref.renderAPI = sl::RenderAPI::eD3D12;
  // ReShade may unload and load this add-on again during startup, and Streamline stays in the process through that, so its slInit is remembered outside the add-on.
  // The mark names this process and this copy of the interposer. Environment variables pass to child processes, and games that start themselves again
  // (a launcher stub, or a restart into the real exe) would otherwise skip slInit in the child, where Streamline was never started: slSetD3DDevice then answers
  // eErrorNotInitialized and DLSS-G never gets the swap chain. A copy of the interposer loaded again after an unload starts uninitialised too.
  wchar_t mark[64] = {};
  swprintf_s(mark, L"%lu:%p", GetCurrentProcessId(), static_cast<void*>(g_interposer));
  wchar_t done[64] = {};
  const DWORD done_length = GetEnvironmentVariableW(L"HSF_SL_BRING_UP", done, static_cast<DWORD>(std::size(done)));
  if (done_length != 0 && done_length < std::size(done) && wcscmp(done, mark) == 0) {
    Line("Streamline was started earlier in this process");
    g_sl_started = true;
    return true;
  }
  if (done_length != 0) Line("Streamline mark from another process or an earlier copy of the interposer (%ls, now %ls): starting it here", done, mark);
  const sl::Result result = GuardedInit(init, pref);
  Line("slInit: %d, from %ls", static_cast<int>(result), dll.c_str());
  if (result != sl::Result::eOk) {
    // Cyberpunk 2077 (2026-12-20), next to the game's own Streamline: slInit crashed half-way inside itself (24, eErrorExceptionHandler), and the game closed
    // two seconds later on every launch. What it did start is shut down again, and the add-on takes the route back (InitFailed).
    g_init_failed = static_cast<int>(result);
    if (g_sl_shutdown != nullptr) Line("slShutdown after the failed slInit: %d", static_cast<int>(GuardedShutdown()));
    return false;
  }
  SetEnvironmentVariableW(L"HSF_SL_BRING_UP", mark);
  g_sl_started = true;
  return true;
}

bool WriteSlot(void** table, int slot, void* value) {
  DWORD old = 0;
  if (!VirtualProtect(&table[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
  table[slot] = value;
  VirtualProtect(&table[slot], sizeof(void*), old, &old);
  return true;
}

// DLSS-G's own calls on ReShade's device go to the native device under it.
// Streamline is told about ReShade's device (see FactoryForDevice), so DLSS-G's command lists, textures and views would be ReShade's too. ReShade then reports them to its add-ons, and RenoDX's
// swap chain mod redirects DLSS-G's copies to its own clones of the back buffers: the screen shows stale, out of order frames. Here, every method of ReShade's device that DLSS-G's code calls
// runs on the native device instead, except making a command queue: DLSS-G's present queue stays ReShade's, which is what RTSS needs. The game and everyone else still get ReShade's device.
// Only the calls from HSF's own Streamline folder, nvngx_dlssg.dll and the driver's newer copies of them count as DLSS-G's, and calls from NVAPI and NGX's core when DLSS-G called those: a
// descriptor heap DLSS-G made on the native device must not reach ReShade's methods, which read its handles as ReShade's own. ReShade passes a command list that is not its own straight through to the queue.
namespace route {

constexpr uint32_t SLOT_CREATE_COMMAND_QUEUE = 8;
constexpr uint32_t SLOT_CREATE_COMMAND_QUEUE1 = 75;  // ID3D12Device9
constexpr uint32_t FIRST_SLOT = 3;                   // after IUnknown, whose reference counts stay ReShade's
constexpr uint32_t MAX_SLOTS = 83;                   // methods in ID3D12Device14
constexpr size_t THUNK_SIZE = 96;

// Whose code calls the device. SHARED is NVIDIA's code that works for both DLSS-G and the game's own DLSS (NVAPI, NGX's core): whose call it is depends on who called it.
enum Kind : uint8_t { OTHER, DLSSG, SHARED };

struct Range {
  uintptr_t begin = 0, end = 0;
  Kind kind = OTHER;
};
Range g_ranges[64];
std::atomic<uint32_t> g_range_count{0};
SRWLOCK g_range_lock = SRWLOCK_INIT;
void** g_native_table = nullptr;
uintptr_t g_thunks_begin = 0, g_thunks_end = 0;
std::atomic<uint32_t> g_routed{0};
std::atomic<uint32_t> g_routed_shared{0};

Kind ModuleKind(HMODULE module) {
  wchar_t path[MAX_PATH] = L"";
  if (GetModuleFileNameW(module, path, MAX_PATH) == 0) return OTHER;
  const wchar_t* const name = wcsrchr(path, L'\\') != nullptr ? wcsrchr(path, L'\\') + 1 : path;
  if (_wcsicmp(name, L"nvngx_dlssg.dll") == 0) return DLSSG;
  if (_wcsicmp(name, L"nvapi64_impl.dll") == 0 || _wcsicmp(name, L"nvapi64.dll") == 0 || _wcsicmp(name, L"_nvngx.dll") == 0 || _wcsicmp(name, L"nvngx.dll") == 0) return SHARED;
  // The driver runs newer copies of DLSS-G and of Streamline's parts from its own store, under names like 160_E658700.bin: NGX\models\dlssg\... and NGX\models\sl_common_override_0\...
  // The game's own DLSS (models\dlss, models\dlssd) stays on ReShade's device.
  std::wstring lower(path);
  for (wchar_t& c : lower) c = towlower(c);
  if (lower.find(L"\\ngx\\models\\dlssg\\") != std::wstring::npos || lower.find(L"\\ngx\\models\\sl_") != std::wstring::npos) return DLSSG;
  const size_t length = g_folder.size();
  return length != 0 && _wcsnicmp(path, g_folder.c_str(), length) == 0 && (path[length] == L'\\' || path[length] == L'/') ? DLSSG : OTHER;
}

// Whose code is at `address`. Each module is looked up once; the game's calls find their module in the first few entries.
Kind KindAt(uintptr_t address) {
  if (address >= g_thunks_begin && address < g_thunks_end) return OTHER;
  const uint32_t count = g_range_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    if (address >= g_ranges[i].begin && address < g_ranges[i].end) return g_ranges[i].kind;
  }
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(address), &module) || module == nullptr) return OTHER;
  const Kind kind = ModuleKind(module);
  const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
  const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
  AcquireSRWLockExclusive(&g_range_lock);
  const uint32_t now = g_range_count.load(std::memory_order_relaxed);
  bool known = false;
  for (uint32_t i = 0; i < now; ++i) known = known || g_ranges[i].begin == reinterpret_cast<uintptr_t>(module);
  if (!known && now < std::size(g_ranges)) {
    g_ranges[now] = {reinterpret_cast<uintptr_t>(module), reinterpret_cast<uintptr_t>(module) + nt->OptionalHeader.SizeOfImage, kind};
    g_range_count.store(now + 1, std::memory_order_release);
    if (kind != OTHER) {
      wchar_t path[MAX_PATH] = L"";
      GetModuleFileNameW(module, path, MAX_PATH);
      Line("DLSS-G route: %ls is %s", path, kind == DLSSG ? "DLSS-G's: its calls go to the native device" : "shared: its calls go to the native device when DLSS-G made them");
    }
  }
  ReleaseSRWLockExclusive(&g_range_lock);
  return kind;
}

// Whether DLSS-G is among the callers of this call. The unwinder stops at NVAPI's frames, so after the walk the stack itself is read: a value inside DLSS-G's code that follows a call
// instruction is a return address into it. `stack` is where the thunk's caller left its return address.
bool DlssgOnStack(const uintptr_t* stack, int& how) {
  void* frames[48];
  const USHORT count = RtlCaptureStackBackTrace(2, static_cast<DWORD>(std::size(frames)), frames, nullptr);
  for (USHORT i = 0; i < count; ++i) {
    if (KindAt(reinterpret_cast<uintptr_t>(frames[i])) == DLSSG) {
      how = 1;
      return true;
    }
  }
  NT_TIB* const tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  const auto* const top = reinterpret_cast<const uintptr_t*>(tib->StackBase);
  for (const uintptr_t* slot = stack + 1; slot < stack + 1024 && slot < top; ++slot) {
    const uintptr_t value = *slot;
    if (value < 0x10000 || KindAt(value) != DLSSG) continue;
    if (AfterCall(value)) {
      how = 2;
      return true;
    }
  }
  return false;
}

// Called by each method's thunk with where its caller's return address is: the native device's method when the call is DLSS-G's, otherwise nullptr (ReShade's method runs).
void* __stdcall Decide(const uintptr_t* stack, uint32_t slot) {
  if (slot == SLOT_CREATE_COMMAND_QUEUE || slot == SLOT_CREATE_COMMAND_QUEUE1) return nullptr;
  const Kind kind = KindAt(*stack);
  if (kind == OTHER) return nullptr;
  if (kind == SHARED) {
    int how = 0;
    if (!DlssgOnStack(stack, how)) {
      static std::atomic<uint32_t> left{0};
      if (left.fetch_add(1, std::memory_order_relaxed) < 6) Line("DLSS-G route: method %u of the device, from NVIDIA's shared code with no DLSS-G caller found, left to ReShade", slot);
      return nullptr;
    }
    if (g_routed_shared.fetch_add(1, std::memory_order_relaxed) < 12) Line("DLSS-G route: method %u of the device, called for DLSS-G through NVIDIA's shared code (found by %s), sent to the native one", slot, how == 1 ? "the unwinder" : "the stack");
  } else if (g_routed.fetch_add(1, std::memory_order_relaxed) < 12) {
    Line("DLSS-G route: method %u of the device sent to the native one", slot);
  }
  return g_native_table[slot];
}

// Unwind data for the thunks, the same for each: push rcx, push rdx, push r8, push r9, sub rsp 0x28 (prolog of 10 bytes).
struct ThunkUnwind {
  uint8_t version_flags = 1;
  uint8_t prolog_size = 10;
  uint8_t code_count = 5;
  uint8_t frame = 0;
  uint8_t codes[12] = {
      10, 0x42,  // at 10: UWOP_ALLOC_SMALL, (0x28 - 8) / 8 = 4
      6,  0x90,  // at 6: UWOP_PUSH_NONVOL r9
      4,  0x80,  // at 4: UWOP_PUSH_NONVOL r8
      2,  0x20,  // at 2: UWOP_PUSH_NONVOL rdx
      1,  0x10,  // at 1: UWOP_PUSH_NONVOL rcx
      0,  0,     // padding to an even count
  };
};

// x64 thunk for one slot: keeps the four register arguments, asks Decide, then jumps to the native method with the native device as `this`, or to ReShade's method unchanged.
// No ID3D12Device method takes a floating point argument by value, so the vector registers need no saving. Stack arguments are untouched: the stack is back as it came before either jump.
void WriteThunk(uint8_t* code, uint32_t slot, void* native_device, void* reshade_method) {
  uint8_t* p = code;
  const auto put = [&](std::initializer_list<uint8_t> bytes) { for (uint8_t b : bytes) *p++ = b; };
  const auto put64 = [&](const void* value) { std::memcpy(p, &value, 8); p += 8; };
  put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});        // push rcx; push rdx; push r8; push r9
  put({0x48, 0x83, 0xEC, 0x28});                    // sub rsp, 0x28 (shadow space, 16 byte alignment)
  put({0x48, 0x8D, 0x4C, 0x24, 0x48});              // lea rcx, [rsp+0x48]: where the caller's return address is
  put({0xBA});                                      // mov edx, slot
  std::memcpy(p, &slot, 4);
  p += 4;
  put({0x48, 0xB8});                                // mov rax, Decide
  put64(reinterpret_cast<const void*>(&Decide));
  put({0xFF, 0xD0});                                // call rax
  put({0x48, 0x83, 0xC4, 0x28});                    // add rsp, 0x28
  put({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});        // pop r9; pop r8; pop rdx; pop rcx
  put({0x48, 0x85, 0xC0});                          // test rax, rax
  put({0x74, 0x0C});                                // jz to ReShade's method
  put({0x48, 0xB9});                                // mov rcx, native device
  put64(native_device);
  put({0xFF, 0xE0});                                // jmp rax
  put({0x48, 0xB8});                                // mov rax, ReShade's method
  put64(reshade_method);
  put({0xFF, 0xE0});                                // jmp rax
}

// A RenoDX add-on in the process: renodx-*.addon64. The DLSS NR mod (renodx-dlss) does not count: the route is for RenoDX's HDR mods, and with the NR mod
// it took NGX calls the game and the mod make to find DLSS, so neither saw DLSS (Jusant).
bool RenoDxLoaded() {
  HMODULE modules[1024];
  DWORD needed = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) return false;
  const DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), static_cast<DWORD>(std::size(modules)));
  for (DWORD i = 0; i < count; ++i) {
    wchar_t path[MAX_PATH] = L"";
    if (GetModuleFileNameW(modules[i], path, MAX_PATH) == 0) continue;
    const wchar_t* const name = wcsrchr(path, L'\\') != nullptr ? wcsrchr(path, L'\\') + 1 : path;
    if (_wcsnicmp(name, L"renodx", 6) == 0 && _wcsnicmp(name, L"renodx-dlss", 11) != 0) return true;
  }
  return false;
}

// Methods in the newest ID3D12Device both objects have.
uint32_t SlotCount(ID3D12Device* device) {
  const struct { IID iid; uint32_t slots; } versions[] = {
      {__uuidof(ID3D12Device14), 83}, {__uuidof(ID3D12Device13), 82}, {__uuidof(ID3D12Device12), 81}, {__uuidof(ID3D12Device11), 80}, {__uuidof(ID3D12Device10), 79},
      {__uuidof(ID3D12Device9), 76},  {__uuidof(ID3D12Device8), 73},  {__uuidof(ID3D12Device7), 68},  {__uuidof(ID3D12Device6), 66},  {__uuidof(ID3D12Device5), 65},
      {__uuidof(ID3D12Device4), 57},  {__uuidof(ID3D12Device3), 51},  {__uuidof(ID3D12Device2), 48},  {__uuidof(ID3D12Device1), 47},
  };
  for (const auto& version : versions) {
    IUnknown* found = nullptr;
    if (SUCCEEDED(device->QueryInterface(version.iid, reinterpret_cast<void**>(&found))) && found != nullptr) {
      found->Release();
      return version.slots;
    }
  }
  return 44;
}

// mode: -1 when RenoDX is loaded, 0 never, 1 always. Once, before Streamline is told about `reshade_device`.
void Install(ID3D12Device* reshade_device, ID3D12Device* native_device, int mode) {
  static bool done = false;
  if (done || reshade_device == nullptr || native_device == nullptr || reshade_device == native_device) return;
  done = true;
  const bool renodx = RenoDxLoaded();
  if (mode == 0 || (mode < 0 && !renodx)) {
    Line("DLSS-G route: off (RenoDX loaded %d, SlRouteDlssg %d)", renodx ? 1 : 0, mode);
    return;
  }
  const uint32_t slots = std::min({SlotCount(reshade_device), SlotCount(native_device), MAX_SLOTS});
  // The thunks call into this module for as long as the process lives.
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&Decide), &self);
  // The thunks, then their unwind data, then the function table that points each thunk at it.
  const size_t code_size = slots * THUNK_SIZE;
  const size_t unwind_at = code_size;
  const size_t functions_at = unwind_at + ((sizeof(ThunkUnwind) + 7) & ~size_t{7});
  const size_t total = functions_at + slots * sizeof(RUNTIME_FUNCTION);
  auto* const code = static_cast<uint8_t*>(VirtualAlloc(nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  if (code == nullptr) {
    Line("DLSS-G route: no memory for the thunks");
    return;
  }
  g_native_table = *reinterpret_cast<void***>(native_device);
  void** const table = *reinterpret_cast<void***>(reshade_device);
  for (uint32_t slot = FIRST_SLOT; slot < slots; ++slot) WriteThunk(code + slot * THUNK_SIZE, slot, native_device, table[slot]);
  new (code + unwind_at) ThunkUnwind{};
  auto* const functions = reinterpret_cast<RUNTIME_FUNCTION*>(code + functions_at);
  for (uint32_t slot = FIRST_SLOT; slot < slots; ++slot) {
    functions[slot - FIRST_SLOT] = {static_cast<DWORD>(slot * THUNK_SIZE), static_cast<DWORD>(slot * THUNK_SIZE + THUNK_SIZE), static_cast<DWORD>(unwind_at)};
  }
  DWORD old = 0;
  // One protection for all of it: the unwind data shares the thunks' last page.
  VirtualProtect(code, total, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), code, code_size);
  const bool unwind = RtlAddFunctionTable(functions, slots - FIRST_SLOT, reinterpret_cast<DWORD64>(code)) != FALSE;
  g_thunks_begin = reinterpret_cast<uintptr_t>(code);
  g_thunks_end = g_thunks_begin + code_size;
  if (!unwind) Line("DLSS-G route: the thunks' unwind data was not taken");
  if (!VirtualProtect(&table[FIRST_SLOT], (slots - FIRST_SLOT) * sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
    Line("DLSS-G route: ReShade's device table could not be changed");
    return;
  }
  for (uint32_t slot = FIRST_SLOT; slot < slots; ++slot) table[slot] = code + slot * THUNK_SIZE;
  VirtualProtect(&table[FIRST_SLOT], (slots - FIRST_SLOT) * sizeof(void*), old, &old);
  Line("DLSS-G route: on (RenoDX loaded %d, SlRouteDlssg %d), %u methods of ReShade's device %p, native %p", renodx ? 1 : 0, mode, slots - FIRST_SLOT, static_cast<void*>(reshade_device), static_cast<void*>(native_device));
}

}  // namespace route

// Tells Streamline about the device, then gives its factory. nullptr means the game gets a plain swap chain.
// The device comes from the game's queue, so under ReShade it is ReShade's proxy and not the native one. DLSS-G makes its present queue on this device, and RTSS calls D3D11On12CreateDevice
// on what it finds there, which makes dxgi.dll abort under ReShade for any device that is not a proxy (the crash of 0.3.0).
IDXGIFactory2* FactoryForDevice(ID3D12CommandQueue* queue) {
  ID3D12Device* device = nullptr;
  if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr) {
    Line("the game's queue gave no device: left to the game");
    return nullptr;
  }
  if (device == g_device_set) {
    device->Release();
  } else {
    // Before Streamline sees the device: its plugins make objects on it as they start.
    route::Install(device, g_device.load(), g_start_options.route_dlssg);
    // That reference stays: Streamline keeps using the device.
    const sl::Result result = g_sl_set_device(device);
    Line("slSetD3DDevice %p, from the game's queue (native one %p): %d", device, g_device.load(), static_cast<int>(result));
    if (result != sl::Result::eOk) {
      device->Release();
      return nullptr;
    }
    g_device_set = device;
    const LUID luid = device->GetAdapterLuid();
    sl::AdapterInfo info{};
    info.deviceLUID = reinterpret_cast<uint8_t*>(const_cast<LUID*>(&luid));
    info.deviceLUIDSizeInBytes = sizeof(LUID);
    const sl::Result supported = g_sl_is_supported(sl::kFeatureDLSS_G, info);
    g_supported = static_cast<int>(supported);
    Line("DLSS-G on this adapter: %d (0 means supported)", static_cast<int>(supported));
  }
  if (g_sl_factory == nullptr) {
    t_inside = true;
    const HRESULT hr = g_sl_create_factory(0, IID_PPV_ARGS(&g_sl_factory));
    t_inside = false;
    Line("Streamline's factory: 0x%08lx", hr);
    if (FAILED(hr)) g_sl_factory = nullptr;
    if (g_sl_factory != nullptr && g_start_options.manual_hooking) {
      // With manual hooking the factory may come back plain. Streamline's own objects answer this interface; anything else is upgraded.
      IUnknown* base = nullptr;
      if (SUCCEEDED(g_sl_factory->QueryInterface(SL_OBJECT, reinterpret_cast<void**>(&base))) && base != nullptr) {
        base->Release();
        Line("Streamline's factory is already its own");
      } else {
        t_inside = true;
        const sl::Result upgraded = g_sl_upgrade(reinterpret_cast<void**>(&g_sl_factory));
        t_inside = false;
        Line("slUpgradeInterface on the factory: %d", static_cast<int>(upgraded));
      }
    }
  }
  return g_sl_factory;
}

// Who handles Present on the swap chain Streamline made: Streamline sends out generated frames from its own hook there. Logged when it changes (Jusant with RenoDX DLSS
// showed no generated frames at all).
void** g_made_table = nullptr;
std::string g_present_owner;

std::string ModuleAt(const void* address) {
  HMODULE module = nullptr;
  char path[MAX_PATH] = "not a module";
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(address), &module)) return path;
  GetModuleFileNameA(module, path, MAX_PATH);
  const char* const name = std::strrchr(path, '\\') != nullptr ? std::strrchr(path, '\\') + 1 : path;
  char text[MAX_PATH + 32];
  std::snprintf(text, sizeof(text), "%s+0x%llx", name, static_cast<unsigned long long>(static_cast<const char*>(address) - reinterpret_cast<const char*>(module)));
  return text;
}

// Where the code at address goes, following jumps (jmp rel32, jmp [rip+0], and mov rax, imm64; jmp rax) a few steps, as hooks are chained.
std::string Owner(const void* address) {
  std::string out = ModuleAt(address);
  const uint8_t* at = static_cast<const uint8_t*>(address);
  for (int step = 0; step < 6 && at != nullptr; ++step) {
    uint8_t code[16] = {};
    if (!ReadProcessMemory(GetCurrentProcess(), at, code, sizeof(code), nullptr)) break;
    const uint8_t* next = nullptr;
    if (code[0] == 0xE9) {
      int32_t relative;
      std::memcpy(&relative, code + 1, 4);
      next = at + 5 + relative;
    } else if (code[0] == 0xFF && code[1] == 0x25) {
      int32_t relative;
      std::memcpy(&relative, code + 2, 4);
      const uint8_t* const slot = at + 6 + relative;
      if (!ReadProcessMemory(GetCurrentProcess(), slot, &next, sizeof(next), nullptr)) break;
    } else if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0) {
      std::memcpy(&next, code + 2, sizeof(next));
    } else {
      break;
    }
    out += " -> " + ModuleAt(next);
    at = next;
  }
  return out;
}

void CheckPresentOwner() {
  if (g_made_table == nullptr) return;
  void* slots[2] = {};
  if (!ReadProcessMemory(GetCurrentProcess(), g_made_table + 8, &slots[0], sizeof(void*), nullptr) || !ReadProcessMemory(GetCurrentProcess(), g_made_table + 22, &slots[1], sizeof(void*), nullptr)) return;
  const std::string now = "Present " + Owner(slots[0]) + ", Present1 " + Owner(slots[1]);
  if (now == g_present_owner) return;
  g_present_owner = now;
  Line("the swap chain's table %p (%s): %s", g_made_table, Owner(g_made_table).c_str(), now.c_str());
}

// Control-RR enables its bridge once, at add-on load. It observes slUpgradeInterface and
// only installs its factory callbacks if enabled. Check the live callback, not an INI
// value that can change mid-session or outlive the add-on.
namespace controlrr {
constexpr int GET_PRIVATE_DATA = 5, GET_BUFFER = 9, RESIZE_BUFFERS = 13;
using PrivateDataFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIObject*, REFGUID, UINT*, void*);
PrivateDataFn original_data = nullptr;
void** data_table = nullptr;
std::atomic<IDXGIObject*> chain{nullptr};
std::atomic<bool> unverified{false};
MODULEINFO reshade{};

HMODULE Module(const void* address) {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     static_cast<LPCWSTR>(address), &module);
  return module;
}

bool HdrWindow(IDXGIFactory* factory, HWND window) {
  const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
  if (!monitor) return false;
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(factory->EnumAdapters(i, &adapter))) return false;
    for (UINT j = 0;; ++j) {
      ComPtr<IDXGIOutput> output;
      if (FAILED(adapter->EnumOutputs(j, &output))) break;
      ComPtr<IDXGIOutput6> output6;
      DXGI_OUTPUT_DESC1 desc{};
      if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor)
        return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    }
  }
}

HMODULE Offer(IDXGIFactory* native, IDXGIFactory2* factory, int slot, HWND window, DXGI_FORMAT format) {
  if (format != DXGI_FORMAT_R16G16B16A16_FLOAT || !t_game_queue || !window) return nullptr;
  const HMODULE rr = GetModuleHandleW(L"renodx-control-rr.addon64");
  if (!rr || GetModuleHandleW(L"Control_DX12.exe") != GetModuleHandleW(nullptr)) return nullptr;
  // Never give a second add-on a table already wrapped by HSF's FP16 GetBuffer.
  if (g_swap_chains.load() != 0 && !chain.load() && !unverified.load()) return nullptr;
  const HMODULE wrapper = Module(g_table);
  if (!wrapper || !GetProcAddress(wrapper, "ReShadeRegisterAddon") || !HdrWindow(native, window)) {
    Line("Control-RR: no matching HDR window and ReShade wrapper; keeping HSF conversion");
    return nullptr;
  }
  void** const table = *reinterpret_cast<void***>(factory);
  if (Module(table[slot]) != rr && !g_start_options.manual_hooking) {
    // Streamline's default mode accepts an already-upgraded factory unchanged.
    // This lets Control-RR see it, just as it sees a host's manual upgrade.
    ComPtr<IUnknown> base;
    if (SUCCEEDED(factory->QueryInterface(SL_OBJECT, reinterpret_cast<void**>(base.GetAddressOf()))) && base) {
      void* proxy = factory;
      if (g_sl_upgrade(&proxy) != sl::Result::eOk || proxy != factory) return nullptr;
    }
  }
  if (Module(table[slot]) != rr) {
    Line("Control-RR: HDR10 bridge off or not attached; keeping HSF conversion");
    return nullptr;
  }
  if (!data_table && !GetModuleInformation(GetCurrentProcess(), wrapper, &reshade, sizeof(reshade))) return nullptr;
  return rr;
}

// Control-RR gives ReShade a linear FP16 surface, but presents a PQ image to
// Streamline. Private data written on that proxy reaches the physical chain too.
// Keep the real tag intact and answer only ReShade's query on this one proxy.
HRESULT STDMETHODCALLTYPE ReadData(IDXGIObject* object, REFGUID guid, UINT* size, void* data) {
  if (object == chain.load() && IsEqualGUID(guid, SKID_SWAP_CHAIN_COLOR_SPACE) && size && !unverified.load()) {
    const auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (caller - reinterpret_cast<uintptr_t>(reshade.lpBaseOfDll) < reshade.SizeOfImage) {
      const DXGI_COLOR_SPACE_TYPE linear = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
      const UINT capacity = data ? *size : 0;
      *size = sizeof(linear);
      if (!data) return S_OK;
      if (capacity < sizeof(linear)) return DXGI_ERROR_MORE_DATA;
      std::memcpy(data, &linear, sizeof(linear));
      return S_OK;
    }
  }
  return original_data(object, guid, size, data);
}

// Control-RR owns SetColorSpace1. Keep the underlying 10-bit output tagged as PQ
// for add-ons that query it directly, including after a resize.
void PublishOutput(IDXGISwapChain3* swap) {
  // Control-RR appends these tags after slSetTagForFrame leaves HSF.
  xmx::tagstates::SetExternalHud(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  constexpr auto pq = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
  DXGI_COLOR_SPACE_TYPE current{};
  UINT size = sizeof(current);
  HRESULT hr = swap->GetPrivateData(SKID_SWAP_CHAIN_COLOR_SPACE, &size, &current);
  if (SUCCEEDED(hr) && size != sizeof(current)) hr = E_UNEXPECTED;
  if (hr == DXGI_ERROR_NOT_FOUND || (SUCCEEDED(hr) && current != pq))
    hr = swap->SetPrivateData(SKID_SWAP_CHAIN_COLOR_SPACE, sizeof(pq), &pq);
  Line("Control-RR: HDR10 output metadata before ReShade init: 0x%08lx", hr);
}

bool MatchingBuffers(IDXGISwapChain3* swap) {
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(swap->GetDesc1(&desc)) || desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) return false;
  // Only a live bridge gives non-Streamline callers an FP16 surrogate.
  // Keep no reference across a resize.
  ComPtr<ID3D12Resource> surface;
  if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&surface)))) return false;
  const auto view = surface->GetDesc();
  return view.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && view.Width == desc.Width && view.Height == desc.Height;
}

bool Verify(IUnknown* made, HMODULE rr) {
  ComPtr<IDXGISwapChain3> swap;
  if (FAILED(made->QueryInterface(IID_PPV_ARGS(&swap)))) return false;
  void** const table = *reinterpret_cast<void***>(swap.Get());
  for (int slot : {GET_BUFFER, SLOT_PRESENT, SLOT_PRESENT1, RESIZE_BUFFERS})
    if (Module(table[slot]) != rr) return false;
  if (!MatchingBuffers(swap.Get())) return false;
  if (!data_table) {
    original_data = reinterpret_cast<PrivateDataFn>(table[GET_PRIVATE_DATA]);
    if (original_data && WriteSlot(table, GET_PRIVATE_DATA, reinterpret_cast<void*>(&ReadData))) data_table = table;
  }
  if (table[GET_PRIVATE_DATA] != reinterpret_cast<void*>(&ReadData)) {
    // Publishing PQ without the separate ReShade view would label its linear input as PQ.
    Line("Control-RR: could not expose the FP16 colour space to ReShade");
    return false;
  }
  chain.store(swap.Get());
  PublishOutput(swap.Get());
  Line("Control-RR: HDR10 bridge active; game and ReShade FP16, Streamline RGB10A2, HSF conversion off");
  return true;
}

void Stop() {
  if (chain.exchange(nullptr)) xmx::tagstates::SetExternalHud();
  unverified.store(false);
  if (data_table && data_table[GET_PRIVATE_DATA] == reinterpret_cast<void*>(&ReadData))
    WriteSlot(data_table, GET_PRIVATE_DATA, reinterpret_cast<void*>(original_data));
  data_table = nullptr;
}
}  // namespace controlrr

void AfterSwapChain(HRESULT hr, IUnknown* swap_chain, UINT game_flags, HMODULE rr) {
  Line("swap chain through Streamline: 0x%08lx, %p, game asked for flags 0x%x", hr, swap_chain, game_flags);
  if (SUCCEEDED(hr) && swap_chain != nullptr) {
    g_made_table = *reinterpret_cast<void***>(swap_chain);
    g_made_swap_chain = swap_chain;
    g_present_owner.clear();
    CheckPresentOwner();
    if (controlrr::chain.exchange(nullptr)) xmx::tagstates::SetExternalHud();
    controlrr::unverified.store(false);
    if (rr && !controlrr::Verify(swap_chain, rr)) {
      // The factory callback has already run. Taking over now risks two
      // encoders writing to the same back buffer, particularly after a resize.
      controlrr::unverified.store(true);
      Line("Control-RR: bridge buffers could not be verified; FG paused, turn the bridge off and restart");
    }
  }
  if (FAILED(hr)) {
    g_failed.fetch_add(1);
    return;
  }
  g_swap_chains.fetch_add(1);
  bool loaded = false;
  const sl::Result result = g_sl_is_loaded(sl::kFeatureDLSS_G, loaded);
  g_plugin_loaded = result == sl::Result::eOk && loaded ? 1 : 0;
  Line("DLSS-G's plugin loaded: %d, result %d", loaded ? 1 : 0, static_cast<int>(result));
  void* function = nullptr;
  const sl::Result found = g_sl_get_function(sl::kFeatureDLSS_G, "slDLSSGGetState", function);
  g_sl_dlssg_state = found == sl::Result::eOk ? reinterpret_cast<PFun_slDLSSGGetState*>(function) : nullptr;
  if (found != sl::Result::eOk) Line("slDLSSGGetState: %d", static_cast<int>(found));
  const auto feature_call = [](sl::Feature feature, const char* name, auto*& out) {
    void* call = nullptr;
    const sl::Result got = g_sl_get_function(feature, name, call);
    out = got == sl::Result::eOk ? reinterpret_cast<std::remove_reference_t<decltype(out)>>(call) : nullptr;
    if (out == nullptr) Line("%s: %d", name, static_cast<int>(got));
  };
  feature_call(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_sl_dlssg_options);
  feature_call(sl::kFeatureReflex, "slReflexSetOptions", g_sl_reflex_options);
  feature_call(sl::kFeatureReflex, "slReflexSleep", g_sl_reflex_sleep);
  feature_call(sl::kFeatureReflex, "slReflexGetState", g_sl_reflex_state);
  feature_call(sl::kFeaturePCL, "slPCLSetMarker", g_sl_marker);
  if (g_sl_dlssg_state != nullptr) {
    sl::DLSSGState state{};
    g_sl_dlssg_state(VIEWPORT, state, nullptr);
    g_max_frames = state.numFramesToGenerateMax;
  }
  IDXGISwapChain1* with_desc = nullptr;
  if (swap_chain != nullptr && SUCCEEDED(swap_chain->QueryInterface(IID_PPV_ARGS(&with_desc)))) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (SUCCEEDED(with_desc->GetDesc1(&desc))) g_back_buffers = desc.BufferCount;
    with_desc->Release();
  }
}

// ---- Each frame: tokens and markers, on the thread that presents. ----

sl::FrameToken* g_token = nullptr;
uint32_t g_frame_index = 0;
bool g_marked_submit_end = false;  // this frame's "render submit end" and "present start" are out
bool g_fed_this_frame = false, g_fed_last_frame = false;
uint32_t g_applied_cap = UINT32_MAX;
bool g_applied_boost = false;
bool g_force_sync_logged = false;

// Where each real frame's time goes, for the log: what a five second count of frames cannot show. All on the present thread.
struct FrameTimes {
  double last = 0, average = 0, worst = 0;
  double present_sum = 0, present_worst = 0, sleep_sum = 0, sleep_worst = 0, feed_worst = 0;
  uint32_t frames = 0, spikes = 0;
  double present_now = 0, feed_now = 0, sleep_now = 0;  // this frame's
  // The frames over 1.5x the average, each with where its time went: the worst of each part alone does not say whether they were the same frame.
  struct Stutter {
    float frame, present, feed, sleep, at_s;
  } stutter[8];
} g_times;
double g_times_since = 0;  // when this report's frames began

double NowMs() {
  static const double to_ms = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return 1000.0 / static_cast<double>(frequency.QuadPart);
  }();
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  return static_cast<double>(counter.QuadPart) * to_ms;
}

void CountFrameTime() {
  const double now = NowMs();
  const double gap = g_times.last != 0 ? now - g_times.last : 0;
  g_times.last = now;
  if (g_times_since == 0) g_times_since = now;
  const double present = g_times.present_now, feed = g_times.feed_now, sleep = g_times.sleep_now;
  g_times.present_now = g_times.feed_now = g_times.sleep_now = 0;
  if (gap <= 0 || gap > 1000) return;
  if (g_times.average != 0 && gap > g_times.average * 1.5) {
    if (g_times.spikes < std::size(g_times.stutter))
      g_times.stutter[g_times.spikes] = {static_cast<float>(gap), static_cast<float>(present), static_cast<float>(feed), static_cast<float>(sleep),
                                         static_cast<float>((now - g_times_since) / 1000.0)};
    ++g_times.spikes;
  }
  g_times.average = g_times.average == 0 ? gap : g_times.average * 0.95 + gap * 0.05;
  g_times.worst = std::max(g_times.worst, gap);
  ++g_times.frames;
}

void Mark(sl::PCLMarker marker) {
  if (g_sl_marker != nullptr && g_token != nullptr) g_sl_marker(marker, *g_token);
}

// Low latency is always on: DLSS-G refuses to run without it.
void ApplyReflex() {
  const uint32_t cap = g_cap_fps.load();
  const bool boost = g_boost.load();
  if (g_sl_reflex_options == nullptr || (cap == g_applied_cap && boost == g_applied_boost)) return;
  g_applied_cap = cap;
  g_applied_boost = boost;
  sl::ReflexOptions reflex{};
  reflex.mode = boost ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
  reflex.frameLimitUs = cap != 0 ? 1000000u / cap : 0;
  const sl::Result result = g_sl_reflex_options(reflex);
  Line("Reflex: low latency%s, FPS cap %u: %d", boost ? " + boost" : "", cap, static_cast<int>(result));
}

void BeginFrame(bool sleep) {
  ApplyReflex();
  g_token = nullptr;
  g_marked_submit_end = false;
  if (g_sl_new_token == nullptr || g_sl_marker == nullptr) return;
  const uint32_t index = ++g_frame_index;
  if (g_sl_new_token(g_token, &index) != sl::Result::eOk) {
    g_token = nullptr;
    return;
  }
  if (sleep && g_sleep_on.load() && g_sl_reflex_sleep != nullptr) {
    const double before = NowMs();
    g_sl_reflex_sleep(*g_token);
    if (anr::Making()) anr::pace::Hold(g_sl_reflex_state, index, &LogLine);
    const double slept = NowMs() - before;
    g_times.sleep_sum += slept;
    g_times.sleep_now = slept;
    g_times.sleep_worst = std::max(g_times.sleep_worst, slept);
  }
  Mark(sl::PCLMarker::eSimulationStart);
}

// ---- DLSS-G's options ----

// MFG-Unlocker (any file name: it is known by its status export) changes DLSS-G's frame count from its own menu by rewriting the next
// slDLSSGSetOptions call. Looked for again every 5 s, since it can load after HSF.
bool FrameCountModLoaded(ULONGLONG now) {
  static ULONGLONG checked = 0;
  static bool found = false;
  if (checked != 0 && now - checked < 5000) return found;
  checked = now;
  HMODULE modules[1024];
  DWORD bytes = 0;
  bool any = false;
  if (EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes))
    for (DWORD i = 0; i < std::min<DWORD>(bytes / sizeof(HMODULE), 1024) && !any; ++i) any = GetProcAddress(modules[i], "MfgUnlockSingleModuleQuery") != nullptr;
  if (any && !found) Line("MFG-Unlocker is loaded: DLSS-G's options go again twice a second so its menu can change the frame count");
  found = any;
  return found;
}

struct AppliedOptions {
  bool set = false, on = false;
  ULONGLONG sent = 0;
  uint32_t frames = 0, width = 0, height = 0, input_width = 0, input_height = 0;
  DXGI_FORMAT colour = DXGI_FORMAT_UNKNOWN, motion = DXGI_FORMAT_UNKNOWN;
  bool dynamic = false;
} g_options;

void SetOptions(bool on, uint32_t frames, uint32_t width, uint32_t height, uint32_t input_width, uint32_t input_height, DXGI_FORMAT colour, DXGI_FORMAT motion, bool dynamic, uint32_t in_use_width, uint32_t in_use_height) {
  if (g_sl_dlssg_options == nullptr) return;
  const uint32_t most = std::max(g_max_frames.load(), 1u);
  frames = std::clamp(frames, 1u, most);
  AppliedOptions& a = g_options;
  const ULONGLONG now = GetTickCount64();
  // While MFG-Unlocker is loaded the same options go again twice a second (quietly), so a frame count picked in its menu lands within
  // half a second instead of waiting for HSF's own next change.
  const bool same = a.set && a.on == on && a.frames == frames && a.width == width && a.height == height && a.input_width == input_width && a.input_height == input_height && a.colour == colour && a.motion == motion && a.dynamic == dynamic;
  if (same && (now - a.sent < 500 || !FrameCountModLoaded(now))) return;
  // A new frame count while generating leaves DLSS-G on but generating nothing, as the helper found: off for one frame first, and the next frame's call turns it on again.
  if (a.set && a.on && on && a.frames != frames) {
    on = false;
    g_new_count_at = now;
  }
  a = {true, on, now, frames, width, height, input_width, input_height, colour, motion, dynamic};
  sl::DLSSGOptions options{};
  options.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
  options.numFramesToGenerate = frames;
  options.numBackBuffers = g_back_buffers;
  options.mvecDepthWidth = input_width;
  options.mvecDepthHeight = input_height;
  options.colorWidth = width;
  options.colorHeight = height;
  options.colorBufferFormat = colour;
  options.mvecBufferFormat = motion;
  options.depthBufferFormat = DXGI_FORMAT_R32_FLOAT;
  options.hudLessBufferFormat = colour;
  // A game's upscaler can change its render size from frame to frame, inside textures that stay one size.
  if (dynamic) {
    options.flags = options.flags | sl::DLSSGFlags::eDynamicResolutionEnabled;
    options.dynamicResWidth = in_use_width;
    options.dynamicResHeight = in_use_height;
  }
  const sl::Result result = g_sl_dlssg_options(VIEWPORT, options);
  g_generating = on;
  if (same) return;
  Line("DLSS-G %s, %u generated per real frame, picture %ux%u format %u, inputs %ux%u: %d", on ? "ON" : "off", frames, width, height, static_cast<unsigned>(colour), input_width, input_height, static_cast<int>(result));
}

// ---- The screen's colour space ----

// A mod such as RenoDX sets the game's colour space (HDR10: ST.2084 with BT.2020 primaries) on the swap chain under ReShade's, which here is Streamline's.
// The swap chain DLSS-G presents on is the one under that, and it must carry the same colour space, or an HDR10 picture shows as SDR. Streamline
// passes it on itself; this only says in the log whether the two agree, once each time that changes. The colour space on the swap chain under
// Streamline is read from the private data RenoDX's ChangeColorSpace (src/utils/swapchain.hpp) writes next to SetColorSpace1, which Special K and
// ReShade read too.
void CheckColourSpace() {
  IUnknown* const native = g_native_swap_chain.load();
  const uint32_t want = g_game_space.load();
  if (native == nullptr || want == UINT32_MAX) return;
  ComPtr<IDXGISwapChain3> swap;
  if (FAILED(native->QueryInterface(IID_PPV_ARGS(&swap)))) return;
  DXGI_COLOR_SPACE_TYPE had = DXGI_COLOR_SPACE_CUSTOM;
  UINT size = sizeof(had);
  const uint32_t has = SUCCEEDED(swap->GetPrivateData(SKID_SWAP_CHAIN_COLOR_SPACE, &size, &had)) && size == sizeof(had) ? static_cast<uint32_t>(had) : UINT32_MAX;
  if (native == g_space_on && want == g_space_set && has == g_space_has) return;
  g_space_on = native;
  g_space_set = want;
  g_space_has = has;
  char text[24] = "not set";
  if (has != UINT32_MAX) std::snprintf(text, sizeof(text), "%u", has);
  Line("colour space: the game's is %u; the swap chain under Streamline (%p) has %s%s", want, static_cast<void*>(native), text,
       has == UINT32_MAX || has == want ? "" : ": they differ, the picture may look wrong");
}

// ---- Present: everything that must be just before or after the real one ----

void BeforePresent() {
  if (g_shut.load(std::memory_order_acquire)) return;
  CheckColourSpace();
  if (g_sl_new_token == nullptr) return;
  if (g_token == nullptr) BeginFrame(false);
  Mark(sl::PCLMarker::eSimulationEnd);
  Mark(sl::PCLMarker::eRenderSubmitStart);
  // The inputs come while the wrapper presents, under this call. After a frame with none, generation stops and this frame's markers go out now.
  g_fed_last_frame = g_fed_this_frame;
  g_fed_this_frame = false;
  if (!g_fed_last_frame) {
    if (g_options.set && g_options.on) {
      Line("no inputs last frame: generation stops");
      const AppliedOptions a = g_options;
      SetOptions(false, a.frames, a.width, a.height, a.input_width, a.input_height, a.colour, a.motion, a.dynamic, a.input_width, a.input_height);
    }
    Mark(sl::PCLMarker::eRenderSubmitEnd);
    Mark(sl::PCLMarker::ePresentStart);
    g_marked_submit_end = true;
  }
}

void AfterPresent() {
  if (g_sl_new_token == nullptr || g_shut.load(std::memory_order_acquire)) return;
  Mark(sl::PCLMarker::ePresentEnd);
  g_presented.fetch_add(1);
  g_presented_total.fetch_add(1, std::memory_order_relaxed);
  BeginFrame(true);
}

// Waiting for vertical sync would hold back DLSS-G's paced frames; while it generates it paces them itself.
UINT SyncFor(UINT asked) {
  if (asked == 0 || !g_generating.load()) return asked;
  if (!g_force_sync_logged) {
    g_force_sync_logged = true;
    Line("the game asks for vsync (%u): presenting without while DLSS-G generates", asked);
  }
  return 0;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swap_chain, UINT sync, UINT flags) {
  if (g_shut.load(std::memory_order_acquire) && swap_chain == g_game_swap_chain.load()) return S_OK;  // Streamline is shut down for the exit
  if (swap_chain != g_game_swap_chain.load() || (flags & DXGI_PRESENT_TEST) != 0) return g_real_present(swap_chain, sync, flags);
  hsf::fp16swap::BeforePresent(swap_chain);
  BeforePresent();
  const double before = NowMs();
  const HRESULT hr = g_real_present(swap_chain, SyncFor(sync), flags);
  const double took = NowMs() - before;
  g_times.present_sum += took;
  g_times.present_now = took;
  g_times.present_worst = std::max(g_times.present_worst, took);
  CountFrameTime();
  AfterPresent();
  return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* swap_chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
  if (g_shut.load(std::memory_order_acquire) && swap_chain == g_game_swap_chain.load()) return S_OK;
  if (swap_chain != g_game_swap_chain.load() || (flags & DXGI_PRESENT_TEST) != 0) return g_real_present1(swap_chain, sync, flags, parameters);
  hsf::fp16swap::BeforePresent(swap_chain);
  BeforePresent();
  const double before = NowMs();
  const HRESULT hr = g_real_present1(swap_chain, SyncFor(sync), flags, parameters);
  const double took = NowMs() - before;
  g_times.present_sum += took;
  g_times.present_now = took;
  g_times.present_worst = std::max(g_times.present_worst, took);
  CountFrameTime();
  AfterPresent();
  return hr;
}

IUnknown* RealQueue(IUnknown* queue);

// `swap_chain` is the one the game holds.
void CatchPresent(IUnknown* swap_chain) {
  if (swap_chain == nullptr || !g_up.load()) return;  // not up: a first launch where Streamline was not brought in, so this one is the game's alone
  void** const table = *reinterpret_cast<void***>(swap_chain);
  g_game_swap_chain = swap_chain;
  // Wrapping Control-RR's GetBuffer would hide the caller it uses to distinguish
  // Streamline from the game. Its resize callback also owns the FP16 surfaces.
  if (g_made_queue != nullptr && !controlrr::chain.load() && !controlrr::unverified.load())
    hsf::fp16swap::Start(swap_chain, g_made_swap_chain, g_made_queue, RealQueue(g_made_queue), &Line, g_made_table);
  if (g_present_table == table) return;
  if (g_present_table != nullptr) {
    Line("a second kind of swap chain: its frames are not followed");
    return;
  }
  g_real_present = reinterpret_cast<PresentFn>(table[SLOT_PRESENT]);
  g_real_present1 = reinterpret_cast<Present1Fn>(table[SLOT_PRESENT1]);
  const bool written = WriteSlot(table, SLOT_PRESENT, reinterpret_cast<void*>(&HookPresent)) && WriteSlot(table, SLOT_PRESENT1, reinterpret_cast<void*>(&HookPresent1));
  Line("following Present on the table %p: %d", table, written ? 1 : 0);
  if (written) g_present_table = table;
}

// Follows the game's new swap chain, unless it did not go through Streamline: a D3D11 game that showed a D3D12 window first gets no markers for its own frames.
void FollowOrLeave(IUnknown* swap_chain) {
  if (!t_left_to_game) return CatchPresent(swap_chain);
  void* gone = swap_chain;
  g_game_swap_chain.compare_exchange_strong(gone, nullptr);  // the followed one was freed and this one came at its address
}

// The queue under a wrapper's. DLSS-G makes the swap chain on a queue of its own, its pacer, on the device it was given, so under ReShade that queue is a proxy, and DXGI must get the real one:
// DXGI ties the back buffers to that queue and the device is lost if it is not the one DLSS-G presents from. ReShade's object keeps the real queue in a field after its method table.
IUnknown* RealQueue(IUnknown* queue) {
  const auto owner_of = [](const void* address) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module);
    return module;
  };
  HMODULE wrapper = nullptr;
  if (g_table != nullptr) wrapper = owner_of(g_table);
  if (wrapper == nullptr || owner_of(*reinterpret_cast<void**>(queue)) != wrapper) return queue;
  void** const words = reinterpret_cast<void**>(queue);
  for (int i = 1; i <= 8; ++i) {
    MEMORY_BASIC_INFORMATION info{};
    void* const word = words[i];
    if (VirtualQuery(word, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY)) == 0) continue;
    void* const table = *static_cast<void**>(word);
    const HMODULE owner = owner_of(table);
    if (owner == nullptr || owner == wrapper) continue;
    ID3D12CommandQueue* real = nullptr;
    if (FAILED(static_cast<IUnknown*>(word)->QueryInterface(IID_PPV_ARGS(&real)))) continue;
    real->Release();
    return static_cast<IUnknown*>(word);
  }
  Line("the real queue under %p was not found", queue);
  return queue;
}

// REFramework (RE engine games) hooks Streamline's linkSwapchainToCmdQueue in sl.dlss_g.dll as soon as that DLL loads, and its hook waits until REFramework has finished
// starting. REFramework finishes starting only after the game's first frame, and the game's first swap chain goes through that function: with HSF bringing DLSS-G in, the
// game waits there for ever on a black screen. When HSF first makes a swap chain through Streamline, Streamline's own bytes go back in place of REFramework's jump, and
// they stay: DLSS-G calls the same function again from Present on its first frames, when REFramework has finished starting, and REFramework's hook then crashes inside
// D3D12 (seen in a hang dump of RE Village). REFramework still finds the swap chain through its Present hook and its hook monitor. Only with REFramework loaded.
struct ForeignJump {
  uint8_t* at = nullptr;
  size_t size = 0;
  uint8_t original[16] = {};
  uint8_t jump[16] = {};
};
ForeignJump g_refw_jump;
bool g_refw_searched = false;

// REFramework is the dinput8.dll that exports its own name for DirectInput8Create.
bool IsReframework(HMODULE module) { return module != nullptr && GetProcAddress(module, "direct_input8_create") != nullptr; }

bool Readable(const void* address, size_t bytes) {
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(address, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
  return static_cast<const uint8_t*>(address) + bytes <= static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize;
}

// Where a jump at code leads: a rel32 jump, maybe on to an absolute one (a relay near the module), or an absolute jump in place. Null if code is not a jump.
const uint8_t* JumpTarget(const uint8_t* code) {
  const auto absolute = [](const uint8_t* at) -> const uint8_t* {
    if (at[0] != 0xFF || at[1] != 0x25 || !Readable(at, 14)) return nullptr;
    int32_t disp = 0;
    std::memcpy(&disp, at + 2, 4);
    if (disp != 0) return nullptr;
    const uint8_t* to = nullptr;
    std::memcpy(&to, at + 6, 8);
    return to;
  };
  if (code[0] == 0xE9) {
    int32_t rel = 0;
    std::memcpy(&rel, code + 1, 4);
    const uint8_t* const to = code + 5 + rel;
    if (!Readable(to, 2)) return nullptr;
    const uint8_t* const on = absolute(to);
    return on != nullptr ? on : to;
  }
  return absolute(code);
}

bool JumpsIntoReframework(const uint8_t* code) {
  const uint8_t* const to = JumpTarget(code);
  HMODULE module = nullptr;
  return to != nullptr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(to), &module) &&
         IsReframework(module);
}

// Whether the file's relocations touch [start, end) (RVAs): such bytes differ from the file because the loader changed them, and are not put back.
bool RelocatedIn(const std::vector<uint8_t>& file, const IMAGE_NT_HEADERS64* nt, DWORD start, DWORD end) {
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
  if (dir.VirtualAddress == 0 || dir.Size == 0) return false;
  const IMAGE_SECTION_HEADER* const sections = IMAGE_FIRST_SECTION(nt);
  size_t raw = 0;
  for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
    const IMAGE_SECTION_HEADER& sec = sections[s];
    if (dir.VirtualAddress >= sec.VirtualAddress && dir.VirtualAddress < sec.VirtualAddress + sec.SizeOfRawData) raw = sec.PointerToRawData + (dir.VirtualAddress - sec.VirtualAddress);
  }
  if (raw == 0 || raw + dir.Size > file.size()) return true;  // unknown: treat as touched
  for (size_t at = raw; at + sizeof(IMAGE_BASE_RELOCATION) <= raw + dir.Size;) {
    IMAGE_BASE_RELOCATION block{};
    std::memcpy(&block, file.data() + at, sizeof(block));
    if (block.SizeOfBlock < sizeof(block) || at + block.SizeOfBlock > raw + dir.Size) break;
    const size_t count = (block.SizeOfBlock - sizeof(block)) / sizeof(WORD);
    for (size_t i = 0; i < count; ++i) {
      WORD entry = 0;
      std::memcpy(&entry, file.data() + at + sizeof(block) + i * sizeof(WORD), sizeof(WORD));
      if ((entry >> 12) == IMAGE_REL_BASED_ABSOLUTE) continue;
      const DWORD rva = block.VirtualAddress + (entry & 0xFFF);
      if (rva < end && rva + 8 > start) return true;
    }
    at += block.SizeOfBlock;
  }
  return false;
}

// Compares sl.dlss_g.dll's code with its file and finds a jump into REFramework. Once per process, and only when REFramework is loaded.
void FindReframeworkJump() {
  if (g_refw_searched || !IsReframework(GetModuleHandleW(L"dinput8.dll"))) return;
  const HMODULE dlssg = GetModuleHandleW(L"sl.dlss_g.dll");
  if (dlssg == nullptr) return;
  g_refw_searched = true;
  wchar_t path[MAX_PATH];
  if (GetModuleFileNameW(dlssg, path, MAX_PATH) == 0) return;
  std::vector<uint8_t> file;
  {
    const HANDLE handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    DWORD got = 0;
    if (GetFileSizeEx(handle, &size) && size.QuadPart > 0 && size.QuadPart < (256ll << 20)) {
      file.resize(static_cast<size_t>(size.QuadPart));
      if (!ReadFile(handle, file.data(), static_cast<DWORD>(file.size()), &got, nullptr) || got != file.size()) file.clear();
    }
    CloseHandle(handle);
  }
  if (file.size() < sizeof(IMAGE_DOS_HEADER)) return;
  const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > file.size()) return;
  const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;
  const IMAGE_SECTION_HEADER* const sections = IMAGE_FIRST_SECTION(nt);
  if (reinterpret_cast<const uint8_t*>(sections + nt->FileHeader.NumberOfSections) > file.data() + file.size()) return;
  uint8_t* const base = reinterpret_cast<uint8_t*>(dlssg);
  for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
    const IMAGE_SECTION_HEADER& sec = sections[s];
    if ((sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
    const size_t size = (std::min)(static_cast<size_t>(sec.Misc.VirtualSize), static_cast<size_t>(sec.SizeOfRawData));
    if (sec.PointerToRawData + size > file.size()) continue;
    uint8_t* const mem = base + sec.VirtualAddress;
    const uint8_t* const disk = file.data() + sec.PointerToRawData;
    for (size_t i = 0; i + 14 <= size; ++i) {
      if (mem[i] == disk[i] || !JumpsIntoReframework(mem + i)) continue;
      size_t end = i + 5;
      for (size_t k = i; k < i + sizeof(g_refw_jump.jump) && k < size; ++k)
        if (mem[k] != disk[k]) end = k + 1;
      if (RelocatedIn(file, nt, sec.VirtualAddress + static_cast<DWORD>(i), sec.VirtualAddress + static_cast<DWORD>(end))) {
        Line("REFramework's jump in sl.dlss_g.dll at %p: relocated bytes next to it, left alone", static_cast<void*>(mem + i));
        return;
      }
      g_refw_jump.at = mem + i;
      g_refw_jump.size = end - i;
      std::memcpy(g_refw_jump.original, disk + i, g_refw_jump.size);
      std::memcpy(g_refw_jump.jump, mem + i, g_refw_jump.size);
      Line("REFramework's hook in sl.dlss_g.dll at %p (+0x%X, %zu bytes): found", static_cast<void*>(mem + i),
           static_cast<unsigned>(sec.VirtualAddress + i), g_refw_jump.size);
      return;
    }
  }
  Line("REFramework is loaded; no hook of its in sl.dlss_g.dll");
}

// Puts Streamline's bytes back in place of REFramework's jump, for good. Does nothing unless REFramework is loaded and its jump is still there.
void LiftReframework() {
  FindReframeworkJump();
  ForeignJump& j = g_refw_jump;
  if (j.at == nullptr || std::memcmp(j.at, j.jump, j.size) != 0) return;
  if (hookpatch::WriteCode(j.at, j.original, j.size))
    Line("REFramework's hook in sl.dlss_g.dll kept lifted: Streamline's own bytes stay in place (REFramework's hook crashes when DLSS-G calls it from Present)");
  else
    Line("REFramework's hook in sl.dlss_g.dll: could not put Streamline's bytes back");
}

// Makes the swap chain through Streamline's factory. `factory` is what reached this layer, which is what DXGI itself must get in the end.
template <typename MakeThrough, typename MakeDirect>
HRESULT ThroughStreamline(IDXGIFactory* factory, IUnknown* queue, UINT game_flags, IUnknown** made,
                          int slot, HWND window, DXGI_FORMAT format, MakeThrough&& through, MakeDirect&& direct) {
  IUnknown* const game_queue = t_game_queue != nullptr ? t_game_queue : queue;
  ID3D12CommandQueue* d3d12_queue = nullptr;
  if (game_queue == nullptr || FAILED(game_queue->QueryInterface(IID_PPV_ARGS(&d3d12_queue)))) {
    Line("swap chain for a device that is not D3D12: left to the game");
    t_left_to_game = true;
    return direct();
  }
  AcquireSRWLockExclusive(&g_create_lock);
  if (g_decide_pending) {
    g_decide_pending = false;
    if (g_start_options.decide()) {
      Line("=== HSF bringing Streamline in on the first launch, from %ls ===", g_folder.c_str());
      g_up = StartStreamline();
    }
  }
  IDXGIFactory2* const sl_factory = g_up.load() ? FactoryForDevice(d3d12_queue) : nullptr;
  d3d12_queue->Release();
  HRESULT hr = E_FAIL;
  if (sl_factory != nullptr) {
    t_inside = true;
    t_native_factory = factory;
    g_made_queue = game_queue;
    LiftReframework();
    const HMODULE rr = controlrr::Offer(factory, sl_factory, slot, window, format);
    hr = through(sl_factory, game_queue, rr != nullptr);
    t_inside = false;
    t_native_factory = nullptr;
    AfterSwapChain(hr, made != nullptr ? *made : nullptr, game_flags, rr);
  }
  ReleaseSRWLockExclusive(&g_create_lock);
  t_left_to_game = sl_factory == nullptr;
  return sl_factory != nullptr ? hr : direct();
}

// The swap chain made through Streamline's factory: an FP16 one is made R10G10B10A2, which DLSS-G takes (fp16_swap.h). Streamline hands the game back
// buffers of its own in that format, and HSF hands the game FP16 ones in their place.
HRESULT NativeForHwnd(IDXGIFactory2* factory, IUnknown* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swap_chain, CreateForHwndFn real) {
  return ThroughStreamline(factory, queue, desc->Flags, reinterpret_cast<IUnknown**>(swap_chain),
                           SLOT_CREATE_FOR_HWND, hwnd, desc->Format,
                           [&](IDXGIFactory2* sl_factory, IUnknown* game_queue, bool bridge) {
                             // The game's own flags. Adding the frame latency waitable for a game that never waits on it turns off the queue limit that holds it back (Red Dead Redemption 2).
                             DXGI_SWAP_CHAIN_DESC1 copy = *desc;
                             const bool local = bridge || fp16swap::Rewrite(copy.Format);
                             return sl_factory->CreateSwapChainForHwnd(game_queue, hwnd, local ? &copy : desc, fullscreen, output, swap_chain);
                           },
                           [&] { return real(factory, queue, hwnd, desc, fullscreen, output, swap_chain); });
}

HRESULT NativeCreate(IDXGIFactory* factory, IUnknown* queue, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swap_chain, CreateSwapChainFn real) {
  return ThroughStreamline(factory, queue, desc->Flags, reinterpret_cast<IUnknown**>(swap_chain),
                           SLOT_CREATE_SWAP_CHAIN, desc->OutputWindow, desc->BufferDesc.Format,
                           [&](IDXGIFactory2* sl_factory, IUnknown* game_queue, bool bridge) {
                             // Control-RR rewrites a legacy descriptor in place. Keep ReShade's original intact.
                             DXGI_SWAP_CHAIN_DESC copy = *desc;
                             const bool local = bridge || fp16swap::Rewrite(copy.BufferDesc.Format);
                             return sl_factory->CreateSwapChain(game_queue, local ? &copy : desc, swap_chain);
                           },
                           [&] { return real(factory, queue, desc, swap_chain); });
}

// Present on DXGI's own swap chain under Streamline: every picture DLSS-G sends out, real and generated, comes through here on the thread that presents it
// (Reflex 2 warps them there, see FollowShownPictures). DXGI's method table is shared by every swap chain DXGI makes, so only g_native_swap_chain is handed on.
std::atomic<ShownPictureFn> g_shown_picture{nullptr};
// The queue DXGI made that swap chain with (DLSS-G's own, the real one under ReShade's): the one its pictures are presented from. Not held, as above.
std::atomic<IUnknown*> g_shown_queue{nullptr};
void** g_shown_table = nullptr;
PresentFn g_shown_real_present = nullptr;
Present1Fn g_shown_real_present1 = nullptr;
std::atomic<uint64_t> g_shown_count{0};

void ShownPicture(IDXGISwapChain* swap_chain, UINT flags) {
  if ((flags & DXGI_PRESENT_TEST) != 0 || static_cast<IUnknown*>(swap_chain) != g_native_swap_chain.load()) return;
  const ShownPictureFn call = g_shown_picture.load();
  if (call == nullptr) return;
  if (g_shown_count.fetch_add(1) == 0) Line("Reflex 2: the first picture DLSS-G sends out on DXGI's swap chain under Streamline was caught");
  call(swap_chain, g_shown_queue.load(), g_generating.load());
}

HRESULT STDMETHODCALLTYPE HookShownPresent(IDXGISwapChain* swap_chain, UINT sync, UINT flags) {
  ShownPicture(swap_chain, flags);
  return g_shown_real_present(swap_chain, sync, flags);
}

HRESULT STDMETHODCALLTYPE HookShownPresent1(IDXGISwapChain1* swap_chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
  ShownPicture(swap_chain, flags);
  return g_shown_real_present1(swap_chain, sync, flags, parameters);
}

// Under g_create_lock.
void CatchShownPresent() {
  IUnknown* const native = g_native_swap_chain.load();
  if (native == nullptr || g_shown_picture.load() == nullptr) return;
  void** const table = *reinterpret_cast<void***>(native);
  if (table == g_shown_table) return;
  if (g_shown_table != nullptr) {
    Line("Reflex 2: DXGI's swap chain under Streamline has another method table now: its pictures are not followed");
    return;
  }
  g_shown_real_present = reinterpret_cast<PresentFn>(table[SLOT_PRESENT]);
  g_shown_real_present1 = reinterpret_cast<Present1Fn>(table[SLOT_PRESENT1]);
  const bool written = WriteSlot(table, SLOT_PRESENT, reinterpret_cast<void*>(&HookShownPresent)) &&
                       WriteSlot(table, SLOT_PRESENT1, reinterpret_cast<void*>(&HookShownPresent1));
  Line("Reflex 2: following Present on DXGI's swap chain under Streamline, table %p (Present %s): %d", static_cast<void*>(table),
       Owner(reinterpret_cast<void*>(g_shown_real_present)).c_str(), written ? 1 : 0);
  if (written) g_shown_table = table;
}

// Streamline's call down to DXGI: the swap chain it makes is the one DLSS-G presents on.
template <typename T>
HRESULT KeepNative(HRESULT hr, T** swap_chain) {
  if (SUCCEEDED(hr) && swap_chain != nullptr && *swap_chain != nullptr) {
    g_native_swap_chain = *swap_chain;
    hsf::fp16swap::SetNative(*swap_chain);
    CatchShownPresent();
  }
  return hr;
}

// Under the wrapper, on DXGI's own table.
HRESULT STDMETHODCALLTYPE HookNativeForHwnd(IDXGIFactory2* factory, IUnknown* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swap_chain) {
  if (t_inside) {
    g_shown_queue = RealQueue(queue);
    return KeepNative(g_native_for_hwnd(factory, g_shown_queue.load(), hwnd, desc, fullscreen, output, swap_chain), swap_chain);
  }
  return NativeForHwnd(factory, queue, hwnd, desc, fullscreen, output, swap_chain, g_native_for_hwnd);
}

HRESULT STDMETHODCALLTYPE HookNativeCreate(IDXGIFactory* factory, IUnknown* queue, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swap_chain) {
  if (t_inside) {
    g_shown_queue = RealQueue(queue);
    return KeepNative(g_native_create(factory, g_shown_queue.load(), desc, swap_chain), swap_chain);
  }
  return NativeCreate(factory, queue, desc, swap_chain, g_native_create);
}

// On the table of the factory the game holds.
HRESULT STDMETHODCALLTYPE HookCreateForHwnd(IDXGIFactory2* factory, IUnknown* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swap_chain) {
  if (t_inside) {
    // Streamline's call down. Its base factory may be the wrapper's: going through that would wrap this swap chain a second time.
    if (g_native_for_hwnd != nullptr && t_native_factory != nullptr) return KeepNative(g_native_for_hwnd(static_cast<IDXGIFactory2*>(t_native_factory), RealQueue(queue), hwnd, desc, fullscreen, output, swap_chain), swap_chain);
    return KeepNative(g_real_for_hwnd(factory, queue, hwnd, desc, fullscreen, output, swap_chain), swap_chain);
  }
  HRESULT hr;
  if (g_native_for_hwnd != nullptr) {
    t_game_queue = queue;
    hr = g_real_for_hwnd(factory, queue, hwnd, desc, fullscreen, output, swap_chain);
    t_game_queue = nullptr;
  } else {
    hr = NativeForHwnd(factory, queue, hwnd, desc, fullscreen, output, swap_chain, g_real_for_hwnd);
  }
  if (SUCCEEDED(hr) && swap_chain != nullptr) FollowOrLeave(*swap_chain);
  return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* factory, IUnknown* queue, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swap_chain) {
  if (t_inside) {
    if (g_native_create != nullptr && t_native_factory != nullptr) return KeepNative(g_native_create(static_cast<IDXGIFactory*>(t_native_factory), RealQueue(queue), desc, swap_chain), swap_chain);
    return KeepNative(g_real_create(factory, queue, desc, swap_chain), swap_chain);
  }
  HRESULT hr;
  if (g_native_create != nullptr) {
    t_game_queue = queue;
    hr = g_real_create(factory, queue, desc, swap_chain);
    t_game_queue = nullptr;
  } else {
    hr = NativeCreate(factory, queue, desc, swap_chain, g_real_create);
  }
  if (SUCCEEDED(hr) && swap_chain != nullptr) FollowOrLeave(*swap_chain);
  return hr;
}

bool IsSystemDxgi(const void* address) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module)) return false;
  wchar_t path[MAX_PATH], system[MAX_PATH];
  if (GetModuleFileNameW(module, path, MAX_PATH) == 0 || GetSystemDirectoryW(system, MAX_PATH) == 0) return false;
  wcscat_s(system, L"\\dxgi.dll");
  return _wcsicmp(path, system) == 0;
}

// DXGI's own factory inside a wrapper's: ReShade's object keeps it in a field just after its method table. Checked by where its methods live, so another wrapper just gets the old order.
void** FindNativeTable(IUnknown* wrapper) {
  void** const words = reinterpret_cast<void**>(wrapper);
  for (int i = 1; i <= 4; ++i) {
    MEMORY_BASIC_INFORMATION info{};
    void* const word = words[i];
    if (VirtualQuery(word, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY)) == 0) continue;
    void** const table = *static_cast<void***>(word);
    if (!IsSystemDxgi(table)) continue;
    if (IsSystemDxgi(table[SLOT_CREATE_SWAP_CHAIN]) && IsSystemDxgi(table[SLOT_CREATE_FOR_HWND])) return table;
  }
  return nullptr;
}

// The table of the factory the game will get: dxgi.dll by that name is the one the game imports, which may be a wrapper such as ReShade's and not the system's.
bool CatchSwapChains() {
  HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
  const auto create = dxgi != nullptr ? reinterpret_cast<CreateFactory2Fn>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
  if (create == nullptr) {
    Line("no CreateDXGIFactory2 in dxgi.dll");
    return false;
  }
  IDXGIFactory2* factory = nullptr;
  const HRESULT hr = create(0, IID_PPV_ARGS(&factory));
  if (FAILED(hr)) {
    Line("a factory to find the method table: 0x%08lx", hr);
    return false;
  }
  void** const table = *reinterpret_cast<void***>(factory);
  g_real_create = reinterpret_cast<CreateSwapChainFn>(table[SLOT_CREATE_SWAP_CHAIN]);
  g_real_for_hwnd = reinterpret_cast<CreateForHwndFn>(table[SLOT_CREATE_FOR_HWND]);
  const bool written = WriteSlot(table, SLOT_CREATE_SWAP_CHAIN, reinterpret_cast<void*>(&HookCreateSwapChain)) && WriteSlot(table, SLOT_CREATE_FOR_HWND, reinterpret_cast<void*>(&HookCreateForHwnd));
  HMODULE owner = nullptr;
  wchar_t owner_path[MAX_PATH] = L"?";
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(table), &owner)) GetModuleFileNameW(owner, owner_path, MAX_PATH);
  Line("catching swap chains on the factory table %p in %ls: %d", table, owner_path, written ? 1 : 0);
  const bool wrapped = !IsSystemDxgi(table);
  void** const native = written && wrapped ? FindNativeTable(factory) : nullptr;
  factory->Release();
  if (!written) return false;
  g_table = table;
  if (native != nullptr) {
    g_native_create = reinterpret_cast<CreateSwapChainFn>(native[SLOT_CREATE_SWAP_CHAIN]);
    g_native_for_hwnd = reinterpret_cast<CreateForHwndFn>(native[SLOT_CREATE_FOR_HWND]);
    const bool under = WriteSlot(native, SLOT_CREATE_SWAP_CHAIN, reinterpret_cast<void*>(&HookNativeCreate)) && WriteSlot(native, SLOT_CREATE_FOR_HWND, reinterpret_cast<void*>(&HookNativeForHwnd));
    Line("under the wrapper, on DXGI's table %p: %d", native, under ? 1 : 0);
    if (under) {
      g_native_table = native;
    } else {
      g_native_create = nullptr;
      g_native_for_hwnd = nullptr;
    }
  } else if (wrapped) {
    Line("this wrapper's own factory was not found: Streamline goes on top of it, so effect textures would come a frame late");
  }
  return true;
}

// ---- This frame's inputs for DLSS-G, recorded on a list of HSF's own ----

static_assert(FrameFeed{}.motion_state == static_cast<unsigned>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = resource;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  list->ResourceBarrier(1, &b);
}

DXGI_FORMAT ReadableFormat(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return format;
  }
}

struct Feeder {
  ID3D12Device* device = nullptr;
  UINT width = 0, height = 0, input_width = 0, input_height = 0;
  DXGI_FORMAT colour_format = DXGI_FORMAT_UNKNOWN, motion_format = DXGI_FORMAT_UNKNOWN;
  ComPtr<ID3D12CommandAllocator> alloc[compose::FRAMES];
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE event = nullptr;
  UINT64 value = 0, alloc_value[compose::FRAMES] = {};
  UINT64 count = 0;
  compose::Pass compose;
  frame_checks::Mask mask;
  bool compose_ready = false, mask_ready = false, had_compose = false;
  debugview::Pass view;
  bool view_tried = false, view_ready = false;
  depthfit::Pass depth_fit;
  bool depth_fit_tried = false, depth_fit_ready = false;
  nvof::Flow nvof;
  ComPtr<ID3D12Resource> mvec, composed, colour;
  // Zero motion in the motion format, for a frame NVIDIA Optical Flow has nothing for while no effect gives a flow (its first, or after a failure).
  // Committed resources start as zeros and nothing writes it; it stays in NON_PIXEL_SHADER_RESOURCE, as NVOF's own result does.
  ComPtr<ID3D12Resource> no_motion;
  D3D12_RESOURCE_STATES mvec_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, colour_state = D3D12_RESOURCE_STATE_COPY_DEST;
  ~Feeder() {
    if (fence && event != nullptr && fence->GetCompletedValue() < value) {
      fence->SetEventOnCompletion(value, event);
      WaitForSingleObject(event, 2000);
    }
    if (event != nullptr) CloseHandle(event);
  }
};
std::unique_ptr<Feeder> g_feeder;
// Feeders of an earlier size whose last commands the GPU may still be running. Waiting for it here would hold the game's thread for up to a frame.
std::vector<std::unique_ptr<Feeder>> g_old_feeders;
void RetireFeeder() {
  if (g_feeder == nullptr) return;
  if (g_old_feeders.size() >= 3) g_old_feeders.erase(g_old_feeders.begin());  // a size that changes every frame: this one waits
  g_old_feeders.push_back(std::move(g_feeder));
}
void FreeOldFeeders() {
  std::erase_if(g_old_feeders, [](const std::unique_ptr<Feeder>& f) { return !f->fence || f->fence->GetCompletedValue() >= f->value; });
}

// With the game's DLSS vectors the compose pass and the mask are off, and they come on when the game's DLSS stops (a menu). Their shaders are compiled on a thread
// of Windows' pool before that.
void CompileShadersAhead() {
  static bool asked = false;
  if (asked) return;
  asked = true;
  HMODULE self = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&CompileShadersAhead), &self)) return;
  const auto work = [](PTP_CALLBACK_INSTANCE instance, void* module) {
    FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
    compose::CompileAhead();
    frame_checks::CompileAhead();
  };
  if (!TrySubmitThreadpoolCallback(work, self, nullptr)) FreeLibrary(self);
}
// A feeder that failed is not made again for the same sizes and formats (MakeFeeder logs why once); new ones try again.
struct FeederKey {
  ID3D12Device* device;
  UINT64 width, input_width;
  UINT height, input_height;
  DXGI_FORMAT colour_format, motion_format;
  bool operator==(const FeederKey&) const = default;
};
bool g_feeder_failed = false;
FeederKey g_feeder_failed_for{};
std::atomic<int> g_nvof_state{0};
void NvofLine(const char* text) { Line("%s", text); }

bool MakeFeeder(const FrameFeed& in, const D3D12_RESOURCE_DESC& back, const D3D12_RESOURCE_DESC& motion) {
  const double began = NowMs();
  auto f = std::make_unique<Feeder>();
  f->device = in.device;
  f->width = static_cast<UINT>(back.Width);
  f->height = back.Height;
  f->input_width = static_cast<UINT>(motion.Width);
  f->input_height = motion.Height;
  f->colour_format = back.Format;
  f->motion_format = motion.Format;
  HRESULT hr = S_OK;
  for (auto& alloc : f->alloc)
    if (SUCCEEDED(hr)) hr = in.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  if (SUCCEEDED(hr)) hr = in.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, f->alloc[0].Get(), nullptr, IID_PPV_ARGS(&f->list));
  if (SUCCEEDED(hr)) hr = f->list->Close();
  if (SUCCEEDED(hr)) hr = in.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f->fence));
  f->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (FAILED(hr) || f->event == nullptr) {
    Line("HSF's command list for the inputs: 0x%08lx", hr);
    return false;
  }
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  const char* what = nullptr;
  const DXGI_FORMAT colour_view = ReadableFormat(back.Format);
  f->compose_ready = in.compose && f->compose.Init(in.device, in.queue, motion.Format, f->input_width, f->input_height, what, hr);
  if (in.compose && !f->compose_ready) Line("compose pass not available: %s (0x%08lx). DLSS-G gets the flow as it is.", what, hr);
  f->mask_ready = in.mask && f->mask.Init(in.device, in.queue, motion.Format, back.Format, colour_view, f->width, f->height, f->input_width, f->input_height, what, hr);
  if (in.mask && !f->mask_ready) Line("HUD mask not available: %s (0x%08lx)", what, hr);
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = motion.Width;
  desc.Height = motion.Height;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Format = motion.Format;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  hr = S_OK;
  if (f->compose_ready || f->mask_ready) hr = in.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&f->mvec));
  if (SUCCEEDED(hr) && f->compose_ready && f->mask_ready) hr = in.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&f->composed));
  if (SUCCEEDED(hr) && in.motion == nullptr) {
    D3D12_RESOURCE_DESC zero = desc;
    zero.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = in.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &zero, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&f->no_motion));
  }
  if (SUCCEEDED(hr) && f->mask_ready) {
    D3D12_RESOURCE_DESC colour = back;
    colour.Flags = D3D12_RESOURCE_FLAG_NONE;
    colour.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    colour.Alignment = 0;
    hr = in.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &colour, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&f->colour));
  }
  if (FAILED(hr)) {
    Line("HSF's textures for the inputs: 0x%08lx", hr);
    return false;
  }
  Line("inputs: flow %ux%u format %u, compose %s, HUD mask %s, made in %.1f ms", f->input_width, f->input_height, static_cast<unsigned>(motion.Format), f->compose_ready ? "on" : "off", f->mask_ready ? "on" : "off",
       NowMs() - began);
  g_feeder = std::move(f);
  return true;
}

void SetConstants(const FrameFeed& in, bool dilated, bool reset, UINT width, UINT height) {
  const auto identity = [] {
    sl::float4x4 m{};
    m.setRow(0, {1, 0, 0, 0});
    m.setRow(1, {0, 1, 0, 0});
    m.setRow(2, {0, 0, 1, 0});
    m.setRow(3, {0, 0, 0, 1});
    return m;
  };
  sl::Constants c{};
  c.cameraViewToClip = c.clipToCameraView = c.clipToLensClip = c.clipToPrevClip = c.prevClipToClip = identity();
  c.jitterOffset = {in.jitter[0], in.jitter[1]};
  c.mvecScale = {in.scale[0], in.scale[1]};
  c.cameraPinholeOffset = {0, 0};
  c.cameraPos = {0, 0, 0};
  c.cameraUp = {0, 1, 0};
  c.cameraRight = {1, 0, 0};
  c.cameraFwd = {0, 0, 1};
  c.cameraNear = 0.1f;
  c.cameraFar = 100.f;
  c.cameraFOV = 1.f;
  c.cameraAspectRatio = static_cast<float>(width) / static_cast<float>(height);
  c.depthInverted = in.depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  c.cameraMotionIncluded = sl::Boolean::eTrue;
  c.motionVectors3D = sl::Boolean::eFalse;
  c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  // The compose pass has already taken each edge's motion from the near surface, so DLSS-G must not widen it again.
  c.motionVectorsDilated = dilated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  c.motionVectorsJittered = in.jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  const sl::Result result = g_sl_constants(c, *g_token, VIEWPORT);
  if (result != sl::Result::eOk) {
    static int logged = 0;
    if (logged++ < 5) Line("slSetConstants: %d", static_cast<int>(result));
  }
}

}  // namespace

void Start(const wchar_t* log_path, const wchar_t* folder, const StartOptions& options) {
  hsflog::Open(log_path);  // the add-on has HSF.log open already; a test opens its own
  g_folder = folder;
  g_start_options = options;
  Line("HSF %s", HSF_VERSION);
  // RenoDX DLSS decides when it starts whether to hook Streamline's Present or ReShade's, and ReShade starts it right after HSF. With ReShade's, DLSS-G showed no frames
  // in Jusant. Loading the DLL does not start Streamline: slInit still waits for the first device. HSF's reference is kept for the life of the process.
  if (options.early_load && GetModuleHandleW(L"sl.interposer.dll") == nullptr) {
    const std::wstring dll = g_folder + L"\\sl.interposer.dll";
    const HMODULE early = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    Line("sl.interposer.dll loaded early, as HSF loads: %s", early != nullptr ? "yes" : "no");
  }
  if (options.preload_ngx && GetModuleHandleW(L"_nvngx.dll") == nullptr) {
    // The driver's NGX folder, as NGX itself finds it.
    wchar_t folder_ngx[MAX_PATH] = L"";
    DWORD size = sizeof(folder_ngx);
    const LSTATUS read = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ, nullptr, folder_ngx, &size);
    if (read != ERROR_SUCCESS || folder_ngx[0] == L'\0') {
      Line("NVIDIA's NGX not loaded early for ReLimiter: the driver's NGX folder is not in the registry (%ld)", static_cast<long>(read));
    } else {
      const std::wstring dll = std::wstring(folder_ngx) + L"\\_nvngx.dll";
      const HMODULE ngx = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      Line("NVIDIA's NGX loaded early for ReLimiter, which hooks it only as it starts: %s (%ls)", ngx != nullptr ? "yes" : "no", dll.c_str());
    }
  }
}

void CheckBridgeBuffers(void* native) {
  if (!native || native != controlrr::chain.load()) return;
  auto* swap = static_cast<IDXGISwapChain3*>(native);
  const bool mismatch = !controlrr::MatchingBuffers(swap);
  if (mismatch) xmx::tagstates::SetExternalHud();
  else controlrr::PublishOutput(swap);
  if (controlrr::unverified.exchange(mismatch) != mismatch)
    Line(mismatch ? "Control-RR: buffer mismatch after resize; FG paused" : "Control-RR: bridge buffers recovered");
}

void NoteDevice(void* device) {
  g_device = static_cast<ID3D12Device*>(device);
  Line("D3D12 device %p", device);
  if (g_tried.exchange(true)) return;
  if (g_start_options.decide != nullptr) {
    g_decide_pending = true;
    if (!CatchSwapChains()) g_decide_pending = false;
    return;
  }
  Line("=== HSF bringing Streamline in, from %ls ===", g_folder.c_str());
  if (!StartStreamline()) return;
  if (!CatchSwapChains()) return;
  g_up = true;
}

void Poll() {
  if (g_sl_dlssg_state == nullptr || g_shut.load(std::memory_order_acquire)) return;
  const uint64_t now = GetTickCount64();
  if (now < g_next_ask) return;
  g_next_ask = now + 100;  // the overlay, the menu and HSF Monitor show the frames on screen from this: a new multiplier must show at once
  sl::DLSSGState state{};
  const sl::Result result = g_sl_dlssg_state(sl::ViewportHandle(0), state, nullptr);
  g_status = static_cast<int>(state.status);
  g_max_frames = state.numFramesToGenerateMax;
  g_shown_per_real = ShownPerReal(g_shown_per_real.load(), state.numFramesActuallyPresented, now - g_new_count_at);
  if (now < g_next_report) return;
  g_next_report = now + 5000;
  CheckPresentOwner();
  Line("DLSS-G: result %d status 0x%x max frames %u showing %u per real frame; real frames +%u, with inputs +%u", static_cast<int>(result), static_cast<uint32_t>(state.status), state.numFramesToGenerateMax,
       state.numFramesActuallyPresented, g_presented.exchange(0), g_fed.exchange(0));
  if (g_times.frames != 0) {
    const double frames = static_cast<double>(g_times.frames);
    Line("frame times: average %.1f ms, worst %.1f, %u over 1.5x average; Present average %.1f worst %.1f, HSF's part of it worst %.1f; Reflex sleep average %.1f worst %.1f", g_times.average, g_times.worst, g_times.spikes, g_times.present_sum / frames, g_times.present_worst, g_times.feed_worst, g_times.sleep_sum / frames, g_times.sleep_worst);
    if (g_times.spikes != 0) {
      char text[900] = "";
      size_t used = 0;
      const uint32_t count = std::min<uint32_t>(g_times.spikes, static_cast<uint32_t>(std::size(g_times.stutter)));
      for (uint32_t i = 0; i < count; ++i) {
        const FrameTimes::Stutter& s = g_times.stutter[i];
        const int written = std::snprintf(text + used, sizeof(text) - used, "%s%.0f ms at +%.1f s (Present %.1f, HSF in it %.1f, Reflex sleep %.1f, rest %.1f)", i == 0 ? "" : "; ", s.frame,
                                          s.at_s, s.present, s.feed, s.sleep, std::max(0.f, s.frame - s.present - s.sleep));
        if (written < 0 || static_cast<size_t>(written) >= sizeof(text) - used) break;
        used += static_cast<size_t>(written);
      }
      Line("stutters (rest = the game, the driver and other add-ons): %s%s", text, count < g_times.spikes ? "; and more" : "");
    }
    const FrameTimes before = g_times;
    g_times = {};
    g_times_since = before.last;
    g_times.last = before.last;
    g_times.average = before.average;
    g_times.present_now = before.present_now;  // this report can fall inside a frame
    g_times.feed_now = before.feed_now;
    g_times.sleep_now = before.sleep_now;
  }
}

void LogLine(const char* text) { Line("%s", text); }

int InitFailed() { return g_init_failed.load(); }

uint32_t FrameIndex() { return g_frame_index; }

void FollowShownPictures(ShownPictureFn call) {
  AcquireSRWLockExclusive(&g_create_lock);
  g_shown_picture = call;
  CatchShownPresent();
  ReleaseSRWLockExclusive(&g_create_lock);
}
ID3D12Device* NgxDevice() { return g_device_set; }

void SetReflex(uint32_t fps_cap, bool boost, bool sleep) {
  g_cap_fps = fps_cap;
  g_boost = boost;
  if (g_sleep_on.exchange(sleep) != sleep) Line("REFLEX: %s", sleep ? "on (the game sleeps on Reflex)" : "off (no Reflex sleep; low latency mode stays on, DLSS-G needs it)");
}

namespace {
bool FeedFrame(const FrameFeed& in);
}

bool Frame(const FrameFeed& in) {
  if (g_shut.load(std::memory_order_acquire)) return false;
  const double before = NowMs();
  const bool fed = FeedFrame(in);
  const double took = NowMs() - before;
  g_times.feed_now += took;
  g_times.feed_worst = std::max(g_times.feed_worst, took);
  return fed;
}

namespace {
bool FeedFrame(const FrameFeed& in) {
  // No flow effect is fine with NVIDIA Optical Flow on: it makes the flow alone, at the depth's size in a format of HSF's choosing.
  const bool nvof_alone = in.motion == nullptr && in.nvof;
  if ((in.motion == nullptr && !nvof_alone) || in.depth == nullptr || in.back_buffer == nullptr) return false;
  if (in.tag == nullptr && (g_sl_tag == nullptr || g_sl_constants == nullptr || g_sl_dlssg_options == nullptr || g_token == nullptr)) return false;
  const D3D12_RESOURCE_DESC back = in.back_buffer->GetDesc();
  if (!in.tag && controlrr::unverified.load()) return false;
  const bool delegated = !in.tag && controlrr::chain.load() != nullptr;
  if (delegated) g_game_space = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
  else if (in.colour_space != UINT32_MAX) g_game_space = in.colour_space;
  // DLSS-G takes SDR or HDR10 frames, not FP16 (NVIDIA's DLSS-G guide, section 11.0): it accepts the options and shows only the real frames. The helper converts
  // FP16 to HDR10 for its own swap chain, but here DLSS-G presents on the game's, so the game (or RenoDX's swap chain setting) has to output HDR10.
  // When HSF converts the game's FP16 frames itself (fp16_swap.h), DLSS-G sees R10G10B10A2 and this is no problem.
  // With Control-RR, our shader inputs are still FP16. Only the DLSS-G options
  // describe the 10-bit image the bridge produces just before Streamline presents.
  const DXGI_FORMAT output_format = delegated ? DXGI_FORMAT_R10G10B10A2_UNORM : back.Format;
  const bool fp16 = (output_format == DXGI_FORMAT_R16G16B16A16_FLOAT || output_format == DXGI_FORMAT_R16G16B16A16_TYPELESS) && !hsf::fp16swap::Active();
  if (fp16 && !g_fp16.exchange(true)) Line("the swap chain is FP16 (scRGB): DLSS-G generates nothing from it; set the game or RenoDX to HDR10");
  if (!fp16) g_fp16 = false;
  D3D12_RESOURCE_DESC depth_desc = in.depth->GetDesc();
  D3D12_RESOURCE_DESC motion_desc = depth_desc;
  if (nvof_alone) motion_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
  else motion_desc = in.motion->GetDesc();
  // A game's DLSS can give full size vectors with depth at the render size (Unreal Engine 4). DLSS-G takes one size for both, so the depth is brought up to the vectors'
  // (depth_fit.h) and everything below sees it at that size. A flow's smaller depth is still the game's dynamic resolution, below.
  const bool fit_depth = in.dilated && !nvof_alone && (depth_desc.Width < motion_desc.Width || depth_desc.Height < motion_desc.Height);
  if (fit_depth) {
    static bool logged = false;
    if (!logged) Line("depth is %llux%u and the game's full size vectors %llux%u: the depth is brought up to the vectors' size", depth_desc.Width, depth_desc.Height, motion_desc.Width, motion_desc.Height);
    logged = true;
    depth_desc.Width = motion_desc.Width;
    depth_desc.Height = motion_desc.Height;
    depth_desc.Format = DXGI_FORMAT_R32_FLOAT;
  }
  // DLSS-G takes one size for depth and motion. A smaller flow (LumeniteFX Kernel's is 1/8 size, as in FF7R) is brought up to the depth's size by the
  // compose pass, which reads it at its own size; HSF's motion texture and everything sized to the input then follow the depth. LaunchPad's flow already matches.
  // The game's own DLSS data can come in textures of slightly different sizes, padded past the part in use (Gothic 1 Remake: vectors 2295x961, depth 2296x964,
  // 2295x961 in use). Streamline takes them as they are when the extent fits inside both, which is how such a game tags them for its own frame generation. With
  // nothing of HSF's reading the depth at the motion's size (no compose pass, no NVIDIA Optical Flow), both go to DLSS-G with that extent and no resize.
  const bool extent_fits = in.width != 0 && in.height != 0 && !in.compose && !in.nvof && !fit_depth && in.motion != nullptr && in.x + in.width <= motion_desc.Width &&
                           in.y + in.height <= motion_desc.Height && in.x + in.width <= depth_desc.Width && in.y + in.height <= depth_desc.Height;
  const bool resize = !extent_fits && (depth_desc.Width != motion_desc.Width || depth_desc.Height != motion_desc.Height);
  if (extent_fits && (depth_desc.Width != motion_desc.Width || depth_desc.Height != motion_desc.Height)) {
    static bool logged = false;
    if (!logged) Line("depth is %llux%u and the game's vectors %llux%u, with %ux%u in use, which fits both: both go as they are", depth_desc.Width, depth_desc.Height, motion_desc.Width, motion_desc.Height, in.width, in.height);
    logged = true;
  }
  // Only a flow smaller than the depth is brought up. A depth smaller than the flow is a game's dynamic resolution (AC Shadows changes it about three
  // times a second under load): following it rebuilt everything sized to the input, compose pass included, at each change, which shook the picture and
  // crashed the game. Those frames go without HSF's flow instead, and on the in-game route DLSS-G falls back to the game's vectors until the sizes match.
  if (resize && (motion_desc.Width >= depth_desc.Width || motion_desc.Height >= depth_desc.Height)) {
    static int logged = 0;
    if (logged < 3) {
      ++logged;
      Line("depth is %llux%u, smaller than the flow (%llux%u): the game's dynamic resolution; this frame goes without HSF's flow", depth_desc.Width, depth_desc.Height,
           motion_desc.Width, motion_desc.Height);
    }
    return false;
  }
  if (resize) {
    if (!in.compose || (in.width != 0 && in.height != 0)) {
      static bool logged = false;
      if (!logged) Line("depth is %llux%u and flow %llux%u: DLSS-G has one size for both, and only the compose pass (Compose=1, whole picture) can bring the flow to the depth's size, so nothing is generated", depth_desc.Width, depth_desc.Height, motion_desc.Width, motion_desc.Height);
      logged = true;
      return false;
    }
    static bool logged = false;
    if (!logged) Line("depth is %llux%u and flow %llux%u: the compose pass brings the flow to the depth's size", depth_desc.Width, depth_desc.Height, motion_desc.Width, motion_desc.Height);
    logged = true;
    motion_desc.Width = depth_desc.Width;
    motion_desc.Height = depth_desc.Height;
  }
  FreeOldFeeders();
  if (!in.compose || !in.mask) CompileShadersAhead();
  // A new size or format: everything sized to it starts again.
  Feeder* f = g_feeder.get();
  if (f == nullptr || f->device != in.device || f->width != back.Width || f->height != back.Height || f->colour_format != back.Format || f->input_width != motion_desc.Width || f->input_height != motion_desc.Height || f->motion_format != motion_desc.Format ||
      (nvof_alone && !f->no_motion)) {
    RetireFeeder();
    const FeederKey key{in.device, back.Width, motion_desc.Width, back.Height, motion_desc.Height, back.Format, motion_desc.Format};
    if (g_feeder_failed && !(key == g_feeder_failed_for)) g_feeder_failed = false;
    if (!g_feeder_failed && !MakeFeeder(in, back, motion_desc)) {
      g_feeder_failed = true;
      g_feeder_failed_for = key;
    }
    f = g_feeder.get();
    if (f == nullptr) return false;
  }
  if (resize && !f->compose_ready) return false;  // MakeFeeder said why
  if (fit_depth && !f->depth_fit_tried) {
    f->depth_fit_tried = true;
    const char* what = nullptr;
    HRESULT hr = S_OK;
    f->depth_fit_ready = f->depth_fit.Init(in.device, f->input_width, f->input_height, compose::FRAMES, what, hr);
    Line("depth fit pass: %s%s (0x%08lx)", f->depth_fit_ready ? "ready" : "not available: ", f->depth_fit_ready ? "" : what, hr);
  }
  if (fit_depth && !f->depth_fit_ready) return false;
  const UINT frame = static_cast<UINT>(f->count % compose::FRAMES);
  if (f->fence->GetCompletedValue() < f->alloc_value[frame]) {
    f->fence->SetEventOnCompletion(f->alloc_value[frame], f->event);
    WaitForSingleObject(f->event, 200);
  }
  if (f->fence->GetCompletedValue() < f->alloc_value[frame]) {
    Line("the GPU is over 200 ms behind: a frame without inputs");
    return false;
  }
  const bool reset = in.reset || (in.tag == nullptr && (!g_options.set || !g_options.on));
  ID3D12GraphicsCommandList* const list = f->list.Get();
  f->alloc[frame]->Reset();
  list->Reset(f->alloc[frame].Get(), nullptr);
  // The depth everything below reads and DLSS-G gets.
  ID3D12Resource* depth = in.depth;
  if (fit_depth) {
    f->depth_fit.Record(list, frame, in.depth);
    depth = f->depth_fit.Result();
  }
  const bool composing = f->compose_ready && in.compose;
  const bool masking = f->mask_ready && in.mask;
  if (!composing && f->had_compose) f->compose.ForgetHistory();
  f->had_compose = composing;
  // The flow everything below works on: the effect's, or NVIDIA Optical Flow's for this frame in the same size, format and scale. A frame the engine has
  // nothing for (its first, or after a failure) keeps the effect's. The back buffer cannot be read by a shader where it is, so the engine's side copies it.
  ID3D12Resource* flow = in.motion;
  bool flow_made = false;
  if (in.nvof) {
    nvof::Frame n;
    n.colour = in.back_buffer;
    n.colour_view = ReadableFormat(back.Format);
    n.colour_state = static_cast<D3D12_RESOURCE_STATES>(in.back_buffer_state);
    n.copy_colour = true;
    n.depth = depth;
    n.depth_inverted = in.depth_inverted;
    n.width = f->input_width;
    n.height = f->input_height;
    n.format = f->motion_format;
    n.scale[0] = in.scale[0];
    n.scale[1] = in.scale[1];
    n.reset = in.reset;
    n.size = in.nvof_size;
    if (ID3D12Resource* const made = f->nvof.Run(in.device, in.queue, list, n, &NvofLine)) {
      flow = made;
      flow_made = true;
    }
    g_nvof_state = static_cast<int>(f->nvof.GetState());
    if (flow == nullptr) {
      flow = f->no_motion.Get();
      flow_made = true;  // same state as NVOF's result
    }
  } else {
    f->nvof.Forget();
    g_nvof_state = 0;
  }
  const auto mvec_to = [&](D3D12_RESOURCE_STATES state) {
    if (f->mvec_state != state) Barrier(list, f->mvec.Get(), f->mvec_state, state);
    f->mvec_state = state;
  };
  if (composing) {
    ID3D12Resource* const composed_to = masking ? f->composed.Get() : f->mvec.Get();
    if (!masking) mvec_to(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    f->compose.Record(list, frame, flow, depth, composed_to, f->input_width, f->input_height, in.depth_inverted, in.scale, reset);
  }
  if (masking) {
    if (f->colour_state != D3D12_RESOURCE_STATE_COPY_DEST) Barrier(list, f->colour.Get(), f->colour_state, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, in.back_buffer, static_cast<D3D12_RESOURCE_STATES>(in.back_buffer_state), D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(f->colour.Get(), in.back_buffer);
    Barrier(list, in.back_buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, static_cast<D3D12_RESOURCE_STATES>(in.back_buffer_state));
    Barrier(list, f->colour.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    f->colour_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (composing) Barrier(list, f->composed.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    mvec_to(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    f->mask.Record(list, frame, f->colour.Get(), composing ? f->composed.Get() : flow, f->mvec.Get(), in.scale, false);
    if (composing) Barrier(list, f->composed.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  const bool own_motion = composing || masking;
  if (own_motion) mvec_to(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  // Streamline copies both while this list runs, as they are only sure to hold this frame's data until the next frame's effects.
  const bool partial = in.width != 0 && in.height != 0;
  const sl::Extent extent{partial ? in.y : 0, partial ? in.x : 0, partial ? in.width : f->input_width, partial ? in.height : f->input_height};
  ID3D12Resource* const tag_motion = own_motion ? f->mvec.Get() : flow;
  const uint32_t motion_state = static_cast<uint32_t>(own_motion || flow_made ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : in.motion_state);
  const uint32_t depth_state = fit_depth ? static_cast<uint32_t>(depthfit::RESULT_STATE) : in.depth_state;
  if (in.tag != nullptr) {
    const uint32_t ext[4] = {extent.left, extent.top, extent.width, extent.height};
    in.tag(list, depth, depth_state, tag_motion, motion_state, ext, in.scale, composing || in.dilated, in.depth_inverted);
  } else {
    sl::Resource depth_tag(sl::ResourceType::eTex2d, depth, depth_state);
    sl::Resource mvec(sl::ResourceType::eTex2d, tag_motion, motion_state);
    sl::ResourceTag tags[] = {sl::ResourceTag(&depth_tag, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &extent), sl::ResourceTag(&mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &extent)};
    const sl::Result tagged = g_sl_tag(*g_token, VIEWPORT, tags, static_cast<uint32_t>(std::size(tags)), reinterpret_cast<sl::CommandBuffer*>(list));
    if (tagged != sl::Result::eOk) {
      static int logged = 0;
      if (logged++ < 5) Line("slSetTagForFrame: %d", static_cast<int>(tagged));
    }
  }
  // The view goes over the picture after the tags, so DLSS-G still gets this frame's real inputs.
  if (in.view != 0) {
    if (!f->view_tried) {
      f->view_tried = true;
      const char* what = nullptr;
      HRESULT hr = S_OK;
      f->view_ready = f->view.Init(in.device, back.Format, f->width, f->height, what, hr);
      Line("depth and motion view: %s%s (0x%08lx)", f->view_ready ? "ready" : "not available: ", f->view_ready ? "" : what, hr);
    }
    if (f->view_ready)
      f->view.Record(list, frame, static_cast<debugview::Kind>(in.view), tag_motion, depth, partial ? in.x : 0, partial ? in.y : 0, partial ? in.width : 0, partial ? in.height : 0,
                     in.depth_inverted, in.scale, in.back_buffer, static_cast<D3D12_RESOURCE_STATES>(in.back_buffer_state));
  }
  list->Close();
  ID3D12CommandList* const lists[] = {list};
  in.queue->ExecuteCommandLists(1, lists);
  in.queue->Signal(f->fence.Get(), ++f->value);
  f->alloc_value[frame] = f->value;
  ++f->count;
  double ms = 0;
  if (composing && f->compose.TakeAverageMs(600, ms)) Line("compose pass: %.2f ms on the GPU", ms);
  if (masking && f->mask.TakeAverageMs(600, ms)) Line("HUD mask: %.2f ms on the GPU", ms);
  // Someone else's Streamline: its owner sends the constants, options and markers.
  if (in.tag != nullptr) return true;

  SetConstants(in, composing || in.dilated, reset, f->width, f->height);
  SetOptions(in.on, in.frames, f->width, f->height, f->input_width, f->input_height, ReadableFormat(output_format), motion_desc.Format, partial, extent.width, extent.height);
  if (!g_marked_submit_end) {
    Mark(sl::PCLMarker::eRenderSubmitEnd);
    Mark(sl::PCLMarker::ePresentStart);
    g_marked_submit_end = true;
  }
  g_fed_this_frame = true;
  g_fed.fetch_add(1);
  g_fed_total.fetch_add(1, std::memory_order_relaxed);
  return true;
}
}  // namespace

void Stop(bool process_exiting) {
  if (!process_exiting && g_table != nullptr) {
    controlrr::Stop();
    WriteSlot(g_table, SLOT_CREATE_SWAP_CHAIN, reinterpret_cast<void*>(g_real_create));
    WriteSlot(g_table, SLOT_CREATE_FOR_HWND, reinterpret_cast<void*>(g_real_for_hwnd));
    g_table = nullptr;
    if (g_native_table != nullptr) {
      WriteSlot(g_native_table, SLOT_CREATE_SWAP_CHAIN, reinterpret_cast<void*>(g_native_create));
      WriteSlot(g_native_table, SLOT_CREATE_FOR_HWND, reinterpret_cast<void*>(g_native_for_hwnd));
      g_native_table = nullptr;
    }
    if (g_present_table != nullptr) {
      WriteSlot(g_present_table, SLOT_PRESENT, reinterpret_cast<void*>(g_real_present));
      WriteSlot(g_present_table, SLOT_PRESENT1, reinterpret_cast<void*>(g_real_present1));
      g_present_table = nullptr;
    }
    g_shown_picture = nullptr;
    if (g_shown_table != nullptr) {
      WriteSlot(g_shown_table, SLOT_PRESENT, reinterpret_cast<void*>(g_shown_real_present));
      WriteSlot(g_shown_table, SLOT_PRESENT1, reinterpret_cast<void*>(g_shown_real_present1));
      g_shown_table = nullptr;
    }
    g_feeder.reset();
    g_old_feeders.clear();
  } else {
    // The game's queue may be gone already, and the feeder's parts would wait on it.
    (void)g_feeder.release();
    for (auto& old : g_old_feeders) (void)old.release();
  }
  g_sl_dlssg_state = nullptr;
  Line("=== stopped catching swap chains ===");
}

bool NeedsExitShutdown() { return g_sl_started.load() && g_sl_shutdown != nullptr && !g_shut.load(); }

void ShutdownForExit() {
  if (!g_sl_started.load() || g_sl_shutdown == nullptr || g_shut.exchange(true)) return;
  Line("the game is exiting: shutting HSF's Streamline down while its threads still run");
  const sl::Result result = g_sl_shutdown();
  Line("slShutdown: %d", static_cast<int>(result));
  SetEnvironmentVariableW(L"HSF_SL_BRING_UP", nullptr);
  g_sl_dlssg_state = nullptr;
}

Stats GetStats() {
  Stats s{};
  s.streamline_up = g_up.load();
  s.swap_chains = g_swap_chains.load();
  s.failed = g_failed.load();
  s.plugin_loaded = g_plugin_loaded.load();
  s.supported = g_supported.load();
  s.status = g_status.load();
  s.max_frames = g_max_frames.load();
  s.generating = g_generating.load();
  s.shown_per_real = g_shown_per_real.load();
  s.nvof_state = g_nvof_state.load();
  s.fp16 = g_fp16.load();
  s.presented_total = g_presented_total.load(std::memory_order_relaxed);
  s.fed_total = g_fed_total.load(std::memory_order_relaxed);
  return s;
}

}  // namespace hsf::slbring
