// A stand-in D3D12 game for tools\stack_sweep.ps1 (build\x64\d3d12_scene.exe). It holds no HSF code: it acts as a game does, so ReShade, HSF and other
// add-ons load into it from its folder as they would into a real game.
//   With --sl <sl.interposer.dll>, it is a game that ships Streamline: it loads the interposer, starts Streamline with DLSS-G, Reflex and PCL, makes its
//   device and DXGI factory through the interposer's exports, and each frame sends a frame token, Reflex sleep and markers, its depth, motion and hudless
//   picture as frame tags, and the camera constants, then turns DLSS-G on. Without --sl it is a plain D3D12 game.
//   --order reshade-first (default) loads dxgi.dll from its folder (ReShade) before the interposer; --order sl-first loads the interposer first.
// The picture: still grey blocks behind, and bright boxes that move across, with depth and motion vectors that match. A box in a corner is the HUD: it is
// on the screen and not in the hudless picture.
// With --dlss sl or --dlss ngx it renders at two thirds of the window's size and DLSS upscales the picture, as most games do: through Streamline
// (slDLSSSetOptions + slEvaluateFeature, as Shadows and Village do; needs --sl) or straight through NGX (as Unreal games such as Gothic do, with or
// without --sl). That wakes what hooks NGX: RenoDX DLSS (SF's NR mod), GITC Uplift and HSF's NGX route. nvngx_dlss.dll goes next to the exe or Streamline.
// Options: --size WxH (1280x720), --borderless, --hdr10, --fp16, --flags 0xNNN (swap chain flags, e.g. 0x842 as Resident Evil 7 asks), --fps N (60),
// --sl-log (what Streamline and NGX say, in the log), --frames-gen N (frames DLSS-G makes per real frame, default its most), --seconds N (20), --log <path> (d3d12_scene.log next to the exe),
// --fake-focus (this process is told its window has the focus: DLSS-G then also works behind other windows, where this one then opens, or on a hidden Windows desktop),
// --preload <dll> (loaded before anything else: sl.common.dll stands for a game whose Streamline is there before ReShade's add-ons).
// --shared-ngx: DLSS's NGX parameters hold frame generation's entries too, as in a game that runs both through Streamline (Witcher 3), and DLSS starts at frame 60, as after a menu.
// --draw-hud: the HUD is alpha-blended draws on the back buffer, and Streamline gets no hudless picture, as in a game whose own frame generation is off.
// --merge-hud: the HUD's layer is blended onto the picture, which a last draw then puts on the back buffer (AC Shadows); decoy textures look like a layer and a picture, on every
//   other frame after the real ones.
// --hudless-too: with --draw-hud, Streamline does get the hudless picture, as while the game's own frame generation is on.
// --layer-hud: as --draw-hud, but the HUD goes to a layer of its own, cleared to transparent, which one full-screen draw merges with the picture (Witcher 3).
// --turn N: the camera turns N degrees a second past coloured columns that stand still in the world, and the constants carry it (for Reflex 2's warp). Without boxes.
// --sway: with --turn, the camera turns for a second, rests, turns back, rests, and then flicks 35 degrees to the side in 40 ms and back, over and over.
// --hand: with --turn, the camera swings about as unevenly as a hand moves it. --late N: the camera answers the made-up mouse N ms late (with --sway or --hand).
// A made-up mouse (in the block HSF's mouse reader writes) does the same, so the real one does not count.
// --world: with --turn, a world in place of the columns: a patterned floor and sky, posts, and a character in the middle that the camera turns around, with depth, motion and the
//   camera's position to match (for the rim around a character and the screen's edges).
// --no-depth-tag: Streamline gets no depth, as in AC Shadows.
// --no-fg: Streamline runs, DLSS-G stays off.
// --bare-sl: as an Unreal game with its own frame generation off: frame tokens, Reflex and markers, but no tags, constants or DLSS-G options. A second thread, the game thread, asks for
//   the next frame's token while this one renders. --no-markers: without the markers too.
// --token-early N, --token-late N: every Nth frame the thread that draws asks for the next frame's token before this frame's HUD, or for this frame's own only after it.
// tests\shown_addon.cpp saves what then reaches the screen.
// Once a second it logs what DLSS-G says. Exit code 0 when it ran to the end, 3 when it could not start.
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../src/reflex2/mouse_link.h"

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT BUFFERS = 3;
constexpr UINT BOXES = 4;

FILE* g_log = nullptr;
bool g_sl_log = false;  // --sl-log
bool g_fake_focus = false;  // --fake-focus
HWND g_window = nullptr;

void Line(const char* format, ...) {
  char text[1024];
  va_list args;
  va_start(args, format);
  vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  std::printf("scene: %s\n", text);
  std::fflush(stdout);
  if (g_log != nullptr) {
    std::fprintf(g_log, "%s\n", text);
    std::fflush(g_log);
  }
}

struct Options {
  std::wstring sl;  // path to sl.interposer.dll, empty for a plain game
  bool sl_first = false;
  UINT width = 1280, height = 720;
  bool borderless = false, hdr10 = false, fp16 = false;
  UINT flags = 0;
  UINT fps = 60;
  UINT frames_gen = 0;  // 0 = DLSS-G's most
  UINT seconds = 20;
  std::wstring log;
  bool shared_ngx = false;
  bool draw_hud = false;
  UINT hud_vertices = 6;  // --hud-vertices: a real game's HUD draw has many, a full-screen pass 3 to 6
  bool layer_hud = false;
  bool merge_hud = false;
  bool hdr_mixed = false;  // --hdr-hud with markers over things in the world between the HUD pieces, drawn as the HUD is, and at times a veil over all of it
  bool hdr_hud = false;  // the HUD goes onto an R11G11B10 picture, after smoke that belongs to the scenery (RE Village)
  float turn = 0.0f;  // degrees a second
  bool sway = false;
  bool hand = false;
  bool world = false;
  bool no_depth_tag = false;
  double late = 0.0;
  bool no_fg = false;
  bool bare_sl = false, no_markers = false;
  bool hudless_too = false;
  int token_early = 0, token_late = 0;  // --token-early / --token-late: with --bare-sl, every Nth frame
  bool mirrored_depth = false;  // the depth texture has near at 1 while the projection sent has it at 0 (AC Shadows)
  enum class Dlss { kNone, kSl, kNgx } dlss = Dlss::kNone;
};

bool ParseArgs(int argc, wchar_t** argv, Options& o) {
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    const bool more = i + 1 < argc;
    if (a == L"--sl" && more) o.sl = argv[++i];
    else if (a == L"--order" && more) o.sl_first = std::wstring(argv[++i]) == L"sl-first";
    else if (a == L"--size" && more) {
      if (swscanf_s(argv[++i], L"%ux%u", &o.width, &o.height) != 2) return false;
    } else if (a == L"--borderless") o.borderless = true;
    else if (a == L"--sl-log") g_sl_log = true;
    else if (a == L"--fake-focus") g_fake_focus = true;
    else if (a == L"--preload" && more) LoadLibraryExW(argv[++i], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    else if (a == L"--hdr10") o.hdr10 = true;
    else if (a == L"--fp16") o.fp16 = true;
    else if (a == L"--flags" && more) o.flags = static_cast<UINT>(wcstoul(argv[++i], nullptr, 0));
    else if (a == L"--fps" && more) o.fps = std::max(1u, static_cast<UINT>(_wtoi(argv[++i])));
    else if (a == L"--frames-gen" && more) o.frames_gen = static_cast<UINT>(_wtoi(argv[++i]));
    else if (a == L"--seconds" && more) o.seconds = std::max(1u, static_cast<UINT>(_wtoi(argv[++i])));
    else if (a == L"--log" && more) o.log = argv[++i];
    else if (a == L"--shared-ngx") o.shared_ngx = true;
    else if (a == L"--draw-hud") o.draw_hud = true;
    else if (a == L"--hud-vertices" && more) o.hud_vertices = std::max(6, _wtoi(argv[++i]));
    else if (a == L"--layer-hud") o.draw_hud = o.layer_hud = true;
    else if (a == L"--merge-hud") o.draw_hud = o.layer_hud = o.merge_hud = true;
    else if (a == L"--hdr-hud") o.draw_hud = o.hdr_hud = true;
    else if (a == L"--hdr-mixed") o.draw_hud = o.hdr_hud = o.hdr_mixed = true;
    else if (a == L"--sway") o.sway = true;
    else if (a == L"--hand") o.sway = o.hand = true;
    else if (a == L"--world") o.world = true;
    else if (a == L"--no-depth-tag") o.no_depth_tag = true;
    else if (a == L"--late" && i + 1 < argc) o.late = _wtof(argv[++i]);
    else if (a == L"--turn" && more) o.turn = static_cast<float>(_wtof(argv[++i]));
    else if (a == L"--no-fg") o.no_fg = true;
    else if (a == L"--bare-sl") o.bare_sl = o.no_fg = true;
    else if (a == L"--no-markers") o.no_markers = true;
    else if (a == L"--hudless-too") o.hudless_too = true;
    else if (a == L"--token-early" && more) o.token_early = std::max(0, _wtoi(argv[++i]));
    else if (a == L"--token-late" && more) o.token_late = std::max(0, _wtoi(argv[++i]));
    else if (a == L"--mirrored-depth") o.mirrored_depth = true;
    else if (a == L"--dlss" && more) {
      const std::wstring how = argv[++i];
      if (how == L"sl") o.dlss = Options::Dlss::kSl;
      else if (how == L"ngx") o.dlss = Options::Dlss::kNgx;
      else return false;
    }
    else return false;
  }
  return true;
}

// ---- Streamline, as a game calls it ----

struct Streamline {
  HMODULE module = nullptr;
  PFun_slInit* init = nullptr;
  PFun_slSetD3DDevice* set_device = nullptr;
  PFun_slIsFeatureLoaded* is_loaded = nullptr;
  PFun_slGetFeatureFunction* get_function = nullptr;
  PFun_slGetNewFrameToken* new_token = nullptr;
  PFun_slSetTagForFrame* tag = nullptr;
  PFun_slSetConstants* constants = nullptr;
  PFun_slDLSSGSetOptions* dlssg_options = nullptr;
  PFun_slDLSSGGetState* dlssg_state = nullptr;
  PFun_slReflexSetOptions* reflex_options = nullptr;
  PFun_slReflexSleep* reflex_sleep = nullptr;
  PFun_slPCLSetMarker* marker = nullptr;
  PFun_slDLSSSetOptions* dlss_options = nullptr;
  PFun_slEvaluateFeature* evaluate = nullptr;
  PFun_slGetNativeInterface* native = nullptr;
  bool started = false;
} g_sl;

template <typename T>
bool Export(HMODULE module, T*& out, const char* name) {
  out = reinterpret_cast<T*>(GetProcAddress(module, name));
  if (out == nullptr) Line("export missing: %s", name);
  return out != nullptr;
}

// The game thread of an Unreal game, for --bare-sl: it asks for the token of the frame after the one being rendered.
struct GameThread {
  HANDLE go = CreateEventW(nullptr, FALSE, FALSE, nullptr), done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  uint32_t index = 0;
  sl::FrameToken* asked = nullptr;
  bool started = false;
  void Next(uint32_t next) {
    if (!started) {
      started = true;
      std::thread([this] {
        while (WaitForSingleObject(go, INFINITE) == WAIT_OBJECT_0) {
          sl::FrameToken* token = nullptr;
          g_sl.new_token(token, &index);
          asked = token;
          SetEvent(done);
        }
      }).detach();
    }
    index = next;
    SetEvent(go);
    WaitForSingleObject(done, 2000);
  }
} g_game_thread;

constexpr const char* PROJECT_ID = "0d7c3b1e-5a2f-4c8e-9b6d-3e1f7a9c2b54";  // made-up

bool LoadStreamline(const std::wstring& path) {
  g_sl.module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (g_sl.module == nullptr) {
    Line("sl.interposer.dll did not load: %ls (error %lu)", path.c_str(), GetLastError());
    return false;
  }
  Line("sl.interposer.dll loaded: %ls", path.c_str());
  return Export(g_sl.module, g_sl.init, "slInit") && Export(g_sl.module, g_sl.set_device, "slSetD3DDevice") &&
         Export(g_sl.module, g_sl.is_loaded, "slIsFeatureLoaded") && Export(g_sl.module, g_sl.get_function, "slGetFeatureFunction") &&
         Export(g_sl.module, g_sl.new_token, "slGetNewFrameToken") && Export(g_sl.module, g_sl.tag, "slSetTagForFrame") &&
         Export(g_sl.module, g_sl.constants, "slSetConstants") && Export(g_sl.module, g_sl.evaluate, "slEvaluateFeature") &&
         Export(g_sl.module, g_sl.native, "slGetNativeInterface");
}

void StreamlineLine(sl::LogType, const char* text) {
  std::string line = text != nullptr ? text : "";
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
  Line("SL %s", line.c_str());
}

bool StartStreamline(const std::wstring& path, bool dlss) {
  static std::wstring folder;
  folder = path.substr(0, path.find_last_of(L"\\/"));
  const wchar_t* paths[] = {folder.c_str()};
  const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS};
  sl::Preferences pref{};
  pref.showConsole = false;
  pref.logLevel = g_sl_log ? sl::LogLevel::eVerbose : sl::LogLevel::eOff;
  if (g_sl_log) pref.logMessageCallback = StreamlineLine;
  pref.pathsToPlugins = paths;
  pref.numPathsToPlugins = 1;
  pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
  pref.featuresToLoad = features;
  pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(features)) - (dlss ? 0 : 1);
  pref.engine = sl::EngineType::eCustom;
  pref.engineVersion = "1.0";
  pref.projectId = PROJECT_ID;
  pref.renderAPI = sl::RenderAPI::eD3D12;
  const sl::Result result = g_sl.init(pref, sl::kSDKVersion);
  Line("slInit: %d", static_cast<int>(result));
  return result == sl::Result::eOk;
}

template <typename T>
void FeatureFunction(sl::Feature feature, const char* name, T*& out) {
  void* call = nullptr;
  const sl::Result got = g_sl.get_function(feature, name, call);
  out = got == sl::Result::eOk ? reinterpret_cast<T*>(call) : nullptr;
  if (out == nullptr) Line("%s: %d", name, static_cast<int>(got));
}

// ---- Window ----

bool g_quit = false;

// Where the camera looks at a moment, in radians.
float Yaw(const Options& o, double t) {
  if (!o.sway) return static_cast<float>(t) * o.turn * 0.01745329f;
  if (o.hand) return static_cast<float>(o.turn * (0.16 * std::sin(t * 4.1) + 0.07 * std::sin(t * 10.7 + 1.0) + 0.025 * std::sin(t * 23.0 + 2.0)) * 0.01745329);
  const double p = std::fmod(std::max(t, 0.0), 4.0);
  const double flick = 35.0 * (std::clamp((p - 3.2) / 0.04, 0.0, 1.0) - std::clamp((p - 3.6) / 0.04, 0.0, 1.0));
  return static_cast<float>((std::clamp(p, 0.0, 1.0) - std::clamp(p - 1.5, 0.0, 1.0)) * o.turn + flick) * 0.01745329f;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
  if (message == WM_CLOSE || (message == WM_KEYDOWN && w == VK_ESCAPE)) {
    g_quit = true;
    return 0;
  }
  return DefWindowProcW(window, message, w, l);
}

HWND WINAPI OwnWindow() { return g_window; }

// GetForegroundWindow's first bytes become an absolute jump to OwnWindow, in this process only.
void FakeFocus() {
  const HMODULE user = GetModuleHandleW(L"user32.dll");
  auto* const at = user != nullptr ? reinterpret_cast<BYTE*>(GetProcAddress(user, "GetForegroundWindow")) : nullptr;
  DWORD old = 0;
  if (at == nullptr || !VirtualProtect(at, 14, PAGE_EXECUTE_READWRITE, &old)) return;
  BYTE jump[14] = {0xFF, 0x25, 0, 0, 0, 0};
  const auto target = reinterpret_cast<ULONG_PTR>(&OwnWindow);
  memcpy(jump + 6, &target, 8);
  memcpy(at, jump, sizeof(jump));
  VirtualProtect(at, 14, old, &old);
  FlushInstructionCache(GetCurrentProcess(), at, 14);
}

HWND MakeWindow(const Options& o) {
  WNDCLASSW wc{};
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"HsfD3d12Scene";
  RegisterClassW(&wc);
  DWORD style = WS_OVERLAPPEDWINDOW;
  RECT rect{0, 0, static_cast<LONG>(o.width), static_cast<LONG>(o.height)};
  int x = 80, y = 80;
  if (o.borderless) {
    style = WS_POPUP;
    rect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    x = y = 0;
  } else {
    AdjustWindowRect(&rect, style, FALSE);
  }
  HWND window = CreateWindowExW(g_fake_focus ? WS_EX_NOACTIVATE : 0, wc.lpszClassName, L"HSF D3D12 scene", style | (g_fake_focus ? 0 : WS_VISIBLE), x, y, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                wc.hInstance, nullptr);
  if (window != nullptr) {
    if (g_fake_focus) {  // behind the other windows, and the focus stays where it is
      SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
      SetForegroundWindow(window);
      SetFocus(window);
    }
    g_window = window;
    if (g_fake_focus) FakeFocus();
  }
  return window;
}

// ---- Drawing ----

struct Frame {
  ComPtr<ID3D12CommandAllocator> allocator;
  UINT64 fence_value = 0;
};

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = resource;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  return b;
}

ComPtr<ID3D12Resource> MakeTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                   const D3D12_CLEAR_VALUE* clear) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Flags = flags;
  ComPtr<ID3D12Resource> texture;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear, IID_PPV_ARGS(&texture)))) return nullptr;
  return texture;
}

// Streamline's float4x4 starts filled with its "not set" value (3.4e38), so every element is written.
void Identity(sl::float4x4& m) {
  for (int r = 0; r < 4; ++r) m.row[r] = sl::float4(r == 0 ? 1.0f : 0.0f, r == 1 ? 1.0f : 0.0f, r == 2 ? 1.0f : 0.0f, r == 3 ? 1.0f : 0.0f);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  Options o;
  if (!ParseArgs(argc, argv, o)) {
    std::printf("usage: d3d12_scene [--sl <sl.interposer.dll>] [--order reshade-first|sl-first] [--size WxH] [--borderless] [--hdr10|--fp16] [--flags 0xNNN] [--fps N] "
                "[--frames-gen N] [--seconds N] [--log <path>] [--dlss sl|ngx]\n");
    return 3;
  }
  if (o.log.empty()) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    o.log = exe;
    o.log = o.log.substr(0, o.log.find_last_of(L"\\/")) + L"\\d3d12_scene.log";
  }
  if (o.dlss == Options::Dlss::kSl && o.sl.empty()) {
    std::printf("--dlss sl needs --sl\n");
    return 3;
  }
  _wfopen_s(&g_log, o.log.c_str(), L"w");
  Line("start: streamline %ls, order %s, %ux%u %s, %s, swap chain flags 0x%x, %u fps, %u s", o.sl.empty() ? L"none" : o.sl.c_str(), o.sl_first ? "sl-first" : "reshade-first",
       o.width, o.height, o.borderless ? "borderless" : "windowed", o.hdr10 ? "HDR10" : o.fp16 ? "FP16" : "SDR", o.flags, o.fps, o.seconds);
  Line("upscaling: %s", o.dlss == Options::Dlss::kSl ? "DLSS through Streamline" : o.dlss == Options::Dlss::kNgx ? "DLSS through NGX" : "none");

  // Load order: which of ReShade (dxgi.dll in this folder) and Streamline comes first.
  const bool with_sl = !o.sl.empty();
  HMODULE dxgi = nullptr, d3d12 = nullptr;
  if (with_sl && o.sl_first && !LoadStreamline(o.sl)) return 3;
  dxgi = LoadLibraryW(L"dxgi.dll");
  d3d12 = LoadLibraryW(L"d3d12.dll");
  if (dxgi == nullptr || d3d12 == nullptr) {
    Line("dxgi.dll or d3d12.dll did not load");
    return 3;
  }
  if (with_sl && !o.sl_first && !LoadStreamline(o.sl)) return 3;
  wchar_t dxgi_path[MAX_PATH] = {};
  GetModuleFileNameW(dxgi, dxgi_path, MAX_PATH);
  Line("dxgi.dll is %ls", dxgi_path);
  if (with_sl) g_sl.started = StartStreamline(o.sl, o.dlss == Options::Dlss::kSl);

  // A Streamline game makes its device and factory through the interposer's exports.
  using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  using CreateFactoryFn = HRESULT(WINAPI*)(UINT, REFIID, void**);
  const HMODULE device_from = g_sl.started ? g_sl.module : d3d12;
  const HMODULE factory_from = g_sl.started ? g_sl.module : dxgi;
  const auto create_device = reinterpret_cast<CreateDeviceFn>(GetProcAddress(device_from, "D3D12CreateDevice"));
  const auto create_factory = reinterpret_cast<CreateFactoryFn>(GetProcAddress(factory_from, "CreateDXGIFactory2"));
  if (create_device == nullptr || create_factory == nullptr) {
    Line("D3D12CreateDevice or CreateDXGIFactory2 not found");
    return 3;
  }
  ComPtr<IDXGIFactory4> factory;
  ComPtr<ID3D12Device> device;
  HRESULT hr = create_factory(0, IID_PPV_ARGS(&factory));
  if (FAILED(hr)) {
    Line("CreateDXGIFactory2: 0x%08lx", hr);
    return 3;
  }
  hr = create_device(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
  if (FAILED(hr)) {
    Line("D3D12CreateDevice: 0x%08lx", hr);
    return 3;
  }
  if (g_sl.started) Line("slSetD3DDevice: %d", static_cast<int>(g_sl.set_device(device.Get())));

  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> queue;
  if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)))) return 3;

  const HWND window = MakeWindow(o);
  if (window == nullptr) return 3;
  RECT client{};
  GetClientRect(window, &client);
  const UINT width = static_cast<UINT>(client.right - client.left), height = static_cast<UINT>(client.bottom - client.top);
  // With DLSS the game renders smaller (DLSS Quality: two thirds a side) and DLSS fills the window's size.
  const bool dlss = o.dlss != Options::Dlss::kNone;
  const UINT rw = dlss ? std::max(1u, width * 2 / 3) : width, rh = dlss ? std::max(1u, height * 2 / 3) : height;
  if (dlss) Line("render size %ux%u, DLSS output %ux%u", rw, rh, width, height);

  const DXGI_FORMAT format = o.hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : o.fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
  DXGI_SWAP_CHAIN_DESC1 sc{};
  sc.Width = width;
  sc.Height = height;
  sc.Format = format;
  sc.SampleDesc.Count = 1;
  sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sc.BufferCount = BUFFERS;
  sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sc.Flags = o.flags;
  ComPtr<IDXGISwapChain1> swap1;
  hr = factory->CreateSwapChainForHwnd(queue.Get(), window, &sc, nullptr, nullptr, &swap1);
  Line("CreateSwapChainForHwnd: 0x%08lx", hr);
  if (FAILED(hr)) return 3;
  ComPtr<IDXGISwapChain3> swap;
  if (FAILED(swap1.As(&swap))) return 3;
  factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
  if (o.hdr10 || o.fp16) {
    const DXGI_COLOR_SPACE_TYPE space = o.hdr10 ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    Line("SetColorSpace1(%d): 0x%08lx", static_cast<int>(space), swap->SetColorSpace1(space));
  }
  HANDLE waitable = nullptr;
  if ((o.flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
    ComPtr<IDXGISwapChain2> swap2;
    if (SUCCEEDED(swap.As(&swap2))) waitable = swap2->GetFrameLatencyWaitableObject();
  }
  const bool tearing = (o.flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

  // Streamline's features need the device first.
  sl::ViewportHandle viewport{0};
  UINT gen_max = 0;
  if (g_sl.started) {
    bool loaded = false;
    g_sl.is_loaded(sl::kFeatureDLSS_G, loaded);
    Line("DLSS-G loaded: %d", loaded ? 1 : 0);
    FeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_sl.dlssg_options);
    FeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", g_sl.dlssg_state);
    FeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", g_sl.reflex_options);
    FeatureFunction(sl::kFeatureReflex, "slReflexSleep", g_sl.reflex_sleep);
    if (!o.no_markers) FeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", g_sl.marker);
    if (g_sl.reflex_options != nullptr) {
      sl::ReflexOptions reflex{};
      reflex.mode = sl::ReflexMode::eLowLatency;
      reflex.frameLimitUs = 1000000u / o.fps;
      Line("slReflexSetOptions: %d", static_cast<int>(g_sl.reflex_options(reflex)));
    }
    if (g_sl.dlssg_state != nullptr) {
      sl::DLSSGState state{};
      g_sl.dlssg_state(viewport, state, nullptr);
      gen_max = state.numFramesToGenerateMax;
      Line("DLSS-G most frames per real frame: %u", gen_max);
    }
    if (o.dlss == Options::Dlss::kSl) {
      bool dlss_loaded = false;
      g_sl.is_loaded(sl::kFeatureDLSS, dlss_loaded);
      Line("DLSS loaded: %d", dlss_loaded ? 1 : 0);
      FeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", g_sl.dlss_options);
      if (g_sl.dlss_options != nullptr) {
        sl::DLSSOptions d{};
        d.mode = sl::DLSSMode::eMaxQuality;
        d.outputWidth = width;
        d.outputHeight = height;
        d.colorBuffersHDR = o.hdr10 || o.fp16 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        d.useAutoExposure = sl::Boolean::eTrue;
        Line("slDLSSSetOptions: %d", static_cast<int>(g_sl.dlss_options(viewport, d)));
      }
    }
  }

  // DLSS straight through NGX, as Unreal's DLSS plugin calls it. Behind Streamline's proxies NGX gets the real device and command list.
  NVSDK_NGX_Parameter* ngx_params = nullptr;
  NVSDK_NGX_Handle* ngx_handle = nullptr;
  bool ngx_ready = false;
  ID3D12Device* ngx_device = device.Get();
  if (o.dlss == Options::Dlss::kNgx) {
    if (g_sl.started) {
      void* real = nullptr;
      if (g_sl.native(device.Get(), &real) == sl::Result::eOk && real != nullptr) ngx_device = static_cast<ID3D12Device*>(real);
      Line("NGX gets the %s device", ngx_device == device.Get() ? "same" : "real (not Streamline's proxy)");
    }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring folder = exe;
    folder = folder.substr(0, folder.find_last_of(L"\\/"));
    const NVSDK_NGX_Result init = NVSDK_NGX_D3D12_Init_with_ProjectID(PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", folder.c_str(), ngx_device);
    Line("NVSDK_NGX_D3D12_Init_with_ProjectID: 0x%08x", static_cast<unsigned>(init));
    if (!NVSDK_NGX_FAILED(init)) {
      const NVSDK_NGX_Result caps = NVSDK_NGX_D3D12_GetCapabilityParameters(&ngx_params);
      int available = 0;
      if (!NVSDK_NGX_FAILED(caps)) NVSDK_NGX_Parameter_GetI(ngx_params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
      Line("NGX parameters: 0x%08x, DLSS available %d", static_cast<unsigned>(caps), available);
      ngx_ready = !NVSDK_NGX_FAILED(caps) && available != 0;
      if (ngx_ready && o.shared_ngx) ngx_params->Set("DLSSG.EnableInterp", 1u);
    }
  }
  UINT64 dlss_ok = 0, dlss_failed = 0;

  // Render targets: the scene (hudless), depth, motion.
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
  rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  rtv_desc.NumDescriptors = BUFFERS + 6;
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{};
  dsv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  dsv_desc.NumDescriptors = 1;
  ComPtr<ID3D12DescriptorHeap> dsv_heap;
  if (FAILED(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap))) || FAILED(device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&dsv_heap)))) return 3;
  const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const auto rtv = [&](UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(i) * rtv_step;
    return h;
  };
  ComPtr<ID3D12Resource> back[BUFFERS];
  for (UINT i = 0; i < BUFFERS; ++i) {
    if (FAILED(swap->GetBuffer(i, IID_PPV_ARGS(&back[i])))) return 3;
    device->CreateRenderTargetView(back[i].Get(), nullptr, rtv(i));
  }
  const D3D12_RESOURCE_STATES READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  // The scene, depth and motion are at the render size; with DLSS, DLSS writes the window-size picture into "upscaled".
  ComPtr<ID3D12Resource> scene = MakeTexture(device.Get(), rw, rh, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
  ComPtr<ID3D12Resource> motion = MakeTexture(device.Get(), rw, rh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
  D3D12_CLEAR_VALUE depth_clear{};
  depth_clear.Format = DXGI_FORMAT_D32_FLOAT;
  depth_clear.DepthStencil.Depth = o.mirrored_depth ? 0.0f : 1.0f;
  ComPtr<ID3D12Resource> depth = MakeTexture(device.Get(), rw, rh, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, READ, &depth_clear);
  ComPtr<ID3D12Resource> upscaled;
  if (dlss) upscaled = MakeTexture(device.Get(), width, height, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, READ, nullptr);
  if (!scene || !motion || !depth || (dlss && !upscaled)) return 3;
  // What reaches the back buffer, and the hudless picture DLSS-G gets.
  ID3D12Resource* const final_picture = dlss ? upscaled.Get() : scene.Get();
  device->CreateRenderTargetView(scene.Get(), nullptr, rtv(BUFFERS));
  device->CreateRenderTargetView(motion.Get(), nullptr, rtv(BUFFERS + 1));
  D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
  dsv.Format = DXGI_FORMAT_D32_FLOAT;
  dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  device->CreateDepthStencilView(depth.Get(), &dsv, dsv_heap->GetCPUDescriptorHandleForHeapStart());

  // --draw-hud: one box, its corners in pixels as root constants.
  ComPtr<ID3D12RootSignature> hud_root;
  ComPtr<ID3D12PipelineState> hud_pipeline;
  if (o.draw_hud) {
    const char HLSL[] =
        "#define ROOT \"RootConstants(num32BitConstants=8,b0)\"\n"
        "cbuffer C:register(b0){float4 box;float4 colour;};"
        "[RootSignature(ROOT)] float4 vs(uint i:SV_VertexID):SV_Position{const uint2 c[6]={{0,0},{1,0},{0,1},{0,1},{1,0},{1,1}};"
        "return float4(lerp(box.xy,box.zw,float2(c[i%6])),0,1);}"
        "[RootSignature(ROOT)] float4 ps():SV_Target{return colour;}";
    ComPtr<ID3DBlob> vs, ps, errors;
    if (FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "vs", "vs_5_1", 0, 0, &vs, &errors)) ||
        FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "ps", "ps_5_1", 0, 0, &ps, &errors)) ||
        FAILED(device->CreateRootSignature(0, vs->GetBufferPointer(), vs->GetBufferSize(), IID_PPV_ARGS(&hud_root)))) {
      Line("HUD shaders not made: %s", errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "");
      return 3;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = hud_root.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& blend = p.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.NumRenderTargets = 1;
    p.RTVFormats[0] = format;
    p.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&hud_pipeline)))) return 3;
  }

  // --world: every pixel's ray meets the floor, a post, the character or the sky. tests\world.py holds the same picture in Python: change both.
  ComPtr<ID3D12RootSignature> world_root;
  ComPtr<ID3D12PipelineState> world_pipeline;
  if (o.world) {
    const char HLSL[] =
        "#define ROOT \"RootConstants(num32BitConstants=8,b0)\"\n"
        "cbuffer C:register(b0){float2 size;float yaw;float before;float tan_y;float radius;float mirrored;float unused;};"
        "static const float FLOOR=-1.6,HEAD=0.35,BODY=0.32,POST=0.18;"
        "[RootSignature(ROOT)] float4 vs(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0,1);}"
        "float hash(float2 c){uint2 k=uint2(int2(floor(c))+10000);uint n=k.x*374761393u+k.y*668265263u;n=(n^(n>>13))*1274126177u;return float((n^(n>>16))&255u)/255.0;}"
        "float3 paint(float2 c){return float3(hash(c),hash(c+37),hash(c+91))*0.8+0.1;}"
        "float disc(float3 o,float3 d,float2 at,float r){float2 p=o.xz-at;float a=dot(d.xz,d.xz),b=dot(p,d.xz),c=dot(p,p)-r*r,h=b*b-a*c;if(h<0)return 1e9;float t=(-b-sqrt(h))/a;return t>0?t:1e9;}"
        "struct O{float4 colour:SV_Target0;float2 motion:SV_Target1;float depth:SV_Depth;};"
        "[RootSignature(ROOT)] O ps(float4 at:SV_Position){"
        "float2 ndc=at.xy/size*float2(2,-2)+float2(-1,1);float aspect=size.x/size.y;"
        "float3 f=float3(sin(yaw),0,cos(yaw)),r=float3(cos(yaw),0,-sin(yaw));"
        "float3 eye=-f*radius,d=f+r*ndc.x*tan_y*aspect+float3(0,1,0)*ndc.y*tan_y;"
        "float t=500;float3 c;bool own=false;"
        "{float a=atan2(d.x,d.z)*57.29578,e=atan2(d.y,length(d.xz))*57.29578;c=paint(float2(a,e)/2.0+500)*float3(0.6,0.8,1);}"
        "if(d.y<0){float k=(FLOOR-eye.y)/d.y;if(k<60){t=k;float3 h=eye+d*k;c=paint(h.xz/0.5)*float3(0.8,0.9,0.5);}}"
        "for(int i=0;i<28;++i){float w=i*2.399963,q=4.6+0.4*i;float2 at2=float2(sin(w),cos(w))*q;float k=disc(eye,d,at2,POST);float y=eye.y+d.y*k;if(k<t&&y>FLOOR&&y<1.5){t=k;c=paint(float2(i,y/0.3)+200)*0.5+float3(0.4,0.2,0.1);}}"
        "{float k=disc(eye,d,float2(0,0),BODY);float y=eye.y+d.y*k;if(k<t&&y<0.1){t=k;own=true;c=float3(0.95,0.15,0.1)*(frac(y/0.2)<0.5?1.0:0.6);}}"
        "{float3 p=eye-float3(0,HEAD,0);float a=dot(d,d),b=dot(p,d),q=dot(p,p)-0.06,h=b*b-a*q;if(h>0){float k=(-b-sqrt(h))/a;if(k>0&&k<t){t=k;own=true;c=float3(1,0.8,0.6);}}}"
        "O o;o.colour=float4(c,1);"
        "float2 was=ndc;if(!own){float3 f0=float3(sin(before),0,cos(before)),r0=float3(cos(before),0,-sin(before));"
        "float3 v=(t>=500?d*1e5:eye+d*t)+(t>=500?0:f0*radius);float z=dot(v,f0);was=z>0.01?float2(dot(v,r0)/(z*tan_y*aspect),v.y/(z*tan_y)):ndc;}"
        "o.motion=(was-ndc)*float2(0.5,-0.5)*size;"
        "float z=1000.0/(1000.0-0.1)*(1-0.1/t);o.depth=mirrored>0?1-z:z;return o;}";
    ComPtr<ID3DBlob> vs, ps, errors;
    if (FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "vs", "vs_5_1", 0, 0, &vs, &errors)) ||
        FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "ps", "ps_5_1", 0, 0, &ps, &errors)) ||
        FAILED(device->CreateRootSignature(0, vs->GetBufferPointer(), vs->GetBufferSize(), IID_PPV_ARGS(&world_root)))) {
      Line("world shaders not made: %s", errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "");
      return 3;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = world_root.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    p.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.DepthStencilState.DepthEnable = TRUE;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.NumRenderTargets = 2;
    p.RTVFormats[0] = format;
    p.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
    p.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    p.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&world_pipeline)))) return 3;
  }

  // --layer-hud: the finished picture, the HUD's layer and the draw that merges both into the back buffer.
  ComPtr<ID3D12Resource> picture, layer;
  ComPtr<ID3D12DescriptorHeap> merge_heap;
  ComPtr<ID3D12RootSignature> merge_root;
  ComPtr<ID3D12PipelineState> merge_pipeline, blend_pipeline, show_pipeline;
  ComPtr<ID3D12Resource> decoy_picture, decoy_layer;
  if (o.layer_hud) {
    picture = MakeTexture(device.Get(), width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
    layer = MakeTexture(device.Get(), width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC h{};
    h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    h.NumDescriptors = 2;
    h.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!picture || !layer || FAILED(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&merge_heap)))) return 3;
    device->CreateRenderTargetView(picture.Get(), nullptr, rtv(BUFFERS + 2));
    device->CreateRenderTargetView(layer.Get(), nullptr, rtv(BUFFERS + 3));
    D3D12_CPU_DESCRIPTOR_HANDLE srv = merge_heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(picture.Get(), nullptr, srv);
    srv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device->CreateShaderResourceView(layer.Get(), nullptr, srv);
    const char HLSL[] =
        "#define ROOT \"DescriptorTable(SRV(t0,numDescriptors=2))\"\n"
        "Texture2D picture:register(t0);Texture2D layer:register(t1);"
        "[RootSignature(ROOT)] float4 vs(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0,1);}"
        "[RootSignature(ROOT)] float4 ps(float4 p:SV_Position):SV_Target{float4 h=layer[uint2(p.xy)];return float4(lerp(picture[uint2(p.xy)].rgb,h.rgb,h.a),1);}"
        "[RootSignature(ROOT)] float4 hud(float4 p:SV_Position):SV_Target{return layer[uint2(p.xy)];}"
        "[RootSignature(ROOT)] float4 show(float4 p:SV_Position):SV_Target{return float4(picture[uint2(p.xy)].rgb,1);}";
    ComPtr<ID3DBlob> vs, ps, errors;
    if (FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "vs", "vs_5_1", 0, 0, &vs, &errors)) ||
        FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "ps", "ps_5_1", 0, 0, &ps, &errors)) ||
        FAILED(device->CreateRootSignature(0, vs->GetBufferPointer(), vs->GetBufferSize(), IID_PPV_ARGS(&merge_root)))) {
      Line("merge shaders not made: %s", errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "");
      return 3;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = merge_root.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.NumRenderTargets = 1;
    p.RTVFormats[0] = format;
    p.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&merge_pipeline)))) return 3;
    if (o.merge_hud) {
      ComPtr<ID3DBlob> hud_ps, show_ps;
      if (FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "hud", "ps_5_1", 0, 0, &hud_ps, &errors)) ||
          FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, "show", "ps_5_1", 0, 0, &show_ps, &errors))) return 3;
      p.PS = {show_ps->GetBufferPointer(), show_ps->GetBufferSize()};
      if (FAILED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&show_pipeline)))) return 3;
      p.PS = {hud_ps->GetBufferPointer(), hud_ps->GetBufferSize()};
      D3D12_RENDER_TARGET_BLEND_DESC& b = p.BlendState.RenderTarget[0];
      b.BlendEnable = TRUE;
      b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
      b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
      b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      if (FAILED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&blend_pipeline)))) return 3;
      decoy_picture = MakeTexture(device.Get(), width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
      decoy_layer = MakeTexture(device.Get(), width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
      if (!decoy_picture || !decoy_layer) return 3;
      device->CreateRenderTargetView(decoy_picture.Get(), nullptr, rtv(BUFFERS + 4));
      device->CreateRenderTargetView(decoy_layer.Get(), nullptr, rtv(BUFFERS + 5));
    }
  }

  // --hdr-hud: the picture in the game's own colours, a HUD of three pieces (the middle one added, not alpha-blended) and the last pass that brings it to the screen.
  ComPtr<ID3D12Resource> hdr;
  ComPtr<ID3D12DescriptorHeap> hdr_heap;
  ComPtr<ID3D12RootSignature> hdr_root;
  ComPtr<ID3D12PipelineState> hdr_in, hdr_out, hdr_alpha, hdr_smoke, hdr_added;
  if (o.hdr_hud) {
    constexpr DXGI_FORMAT OWN = DXGI_FORMAT_R11G11B10_FLOAT;
    hdr = MakeTexture(device.Get(), width, height, OWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC h{};
    h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    h.NumDescriptors = 2;
    h.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!hdr || FAILED(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&hdr_heap)))) return 3;
    device->CreateRenderTargetView(hdr.Get(), nullptr, rtv(BUFFERS + 2));
    const char HLSL[] =
        "#define ROOT \"RootConstants(num32BitConstants=8,b0),DescriptorTable(SRV(t0,numDescriptors=2))\"\n"
        "cbuffer C:register(b0){float4 box;float4 colour;};Texture2D finished:register(t0);Texture2D own:register(t1);"
        "[RootSignature(ROOT)] float4 full(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0,1);}"
        "[RootSignature(ROOT)] float4 quad(uint i:SV_VertexID):SV_Position{const uint2 c[6]={{0,0},{1,0},{0,1},{0,1},{1,0},{1,1}};return float4(lerp(box.xy,box.zw,float2(c[i])),0,1);}"
        "[RootSignature(ROOT)] float4 in_(float4 p:SV_Position):SV_Target{float3 c=min(finished[uint2(p.xy)].rgb,0.95);return float4(c/(1-c*0.9),1);}"
        "[RootSignature(ROOT)] float4 out_(float4 p:SV_Position):SV_Target{float3 c=own[uint2(p.xy)].rgb;return float4(c/(1+c*0.9),1);}"
        "[RootSignature(ROOT)] float4 plain(float4 p:SV_Position):SV_Target{return colour;}"
        "[RootSignature(ROOT)] float4 smoke(float4 p:SV_Position):SV_Target{return float4(colour.rgb,colour.a*0.5);}";
    const auto make = [&](const char* vs_name, const char* ps_name, DXGI_FORMAT target, int blend, ComPtr<ID3D12PipelineState>& out) {  // blend: 0 off, 1 alpha, 2 added
      ComPtr<ID3DBlob> vs, ps, errors;
      if (FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, vs_name, "vs_5_1", 0, 0, &vs, &errors)) ||
          FAILED(D3DCompile(HLSL, sizeof(HLSL) - 1, nullptr, nullptr, nullptr, ps_name, "ps_5_1", 0, 0, &ps, &errors)) ||
          (!hdr_root && FAILED(device->CreateRootSignature(0, vs->GetBufferPointer(), vs->GetBufferSize(), IID_PPV_ARGS(&hdr_root))))) {
        Line("HDR HUD shaders not made: %s", errors != nullptr ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
      }
      D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
      p.pRootSignature = hdr_root.Get();
      p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
      p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
      D3D12_RENDER_TARGET_BLEND_DESC& b = p.BlendState.RenderTarget[0];
      b.BlendEnable = blend != 0;
      b.SrcBlend = D3D12_BLEND_SRC_ALPHA;
      b.DestBlend = blend == 2 ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
      b.SrcBlendAlpha = D3D12_BLEND_ONE;
      b.DestBlendAlpha = D3D12_BLEND_ZERO;
      b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      p.SampleMask = UINT_MAX;
      p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      p.NumRenderTargets = 1;
      p.RTVFormats[0] = target;
      p.SampleDesc.Count = 1;
      return SUCCEEDED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&out)));
    };
    if (!make("full", "in_", OWN, 0, hdr_in) || !make("full", "out_", format, 0, hdr_out) || !make("quad", "plain", OWN, 1, hdr_alpha) || !make("quad", "smoke", OWN, 1, hdr_smoke) ||
        !make("quad", "plain", OWN, 2, hdr_added)) return 3;
  }

  Frame frames[BUFFERS];
  for (Frame& f : frames)
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.allocator)))) return 3;
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames[0].allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) return 3;
  list->Close();
  // NGX records on the real command list, as it gets the real device.
  ID3D12GraphicsCommandList* ngx_list = list.Get();
  if (o.dlss == Options::Dlss::kNgx && g_sl.started) {
    void* real = nullptr;
    if (g_sl.native(list.Get(), &real) == sl::Result::eOk && real != nullptr) ngx_list = static_cast<ID3D12GraphicsCommandList*>(real);
  }
  ComPtr<ID3D12Fence> fence;
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return 3;
  HANDLE fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  UINT64 fence_next = 1;

  // HDR10 and FP16 want brighter numbers for the same look; the picture only has to move, not look right.
  const float bright = o.fp16 ? 2.0f : 1.0f;
  // The scene is drawn at the render size; the HUD at the window's size.
  const LONG box = static_cast<LONG>(rh / 6);
  const LONG hud_box = static_cast<LONG>(height / 6);
  const float speed = static_cast<float>(rw) / (4.0f * static_cast<float>(o.fps));  // a box crosses the screen in 4 s
  bool options_sent = false;
  UINT64 count = 0;
  UINT presented_seen = 0;
  LARGE_INTEGER freq, start, now;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&start);
  if (o.sway) {
    std::thread([&o, start, freq] {  // ends with the process
      wchar_t name[64];
      swprintf_s(name, hsf::reflex2::kMouseMappingFormat, static_cast<unsigned long>(GetCurrentProcessId()));
      hsf::reflex2::MouseShared* mouse = nullptr;
      for (;; Sleep(1)) {
        if (mouse == nullptr) {
          const HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
          if (mapping != nullptr) mouse = static_cast<hsf::reflex2::MouseShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*mouse)));
          continue;
        }
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double t = static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart);
        InterlockedExchange64(&mouse->acc_x, static_cast<int64_t>(Yaw(o, t + o.late / 1000.0) / 0.01745329f * 45.0f));  // 45 counts a degree
        InterlockedExchange64(&mouse->acc_y, 0);
      }
    }).detach();
  }
  double next_frame = 0.0;
  UINT next_report = 1;
  UINT presents_this_second = 0;
  bool ok = true;

  while (!g_quit) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    QueryPerformanceCounter(&now);
    double t = static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart);
    if (t >= o.seconds) break;
    if (t >= next_report) {
      // DLSS-G makes nothing while the window has no focus, so each line says whether it had it.
      const char* focus = GetForegroundWindow() == window ? "focus" : "NO FOCUS";
      if (g_sl.dlssg_state != nullptr) {
        sl::DLSSGState state{};
        const sl::Result r = g_sl.dlssg_state(viewport, state, nullptr);
        Line("second %u: %u real frames, %s, DLSS-G state %d status 0x%x presented %u", next_report, presents_this_second, focus, static_cast<int>(r),
             static_cast<unsigned>(state.status), state.numFramesActuallyPresented);
        presented_seen = std::max(presented_seen, state.numFramesActuallyPresented);
      } else {
        Line("second %u: %u real frames, %s", next_report, presents_this_second, focus);
      }
      presents_this_second = 0;
      ++next_report;
    }
    // Without Streamline's Reflex the scene holds its own frame rate.
    if (g_sl.reflex_sleep == nullptr) {
      if (t < next_frame) {
        Sleep(static_cast<DWORD>(std::max(0.0, (next_frame - t) * 1000.0 - 0.5)));
        continue;
      }
      next_frame = std::max(next_frame + 1.0 / o.fps, t);
    }
    if (waitable != nullptr) WaitForSingleObjectEx(waitable, 1000, TRUE);

    sl::FrameToken* token = nullptr;
    bool late_token = false;
    if (g_sl.started) {
      const uint32_t index = static_cast<uint32_t>(count);
      late_token = o.bare_sl && o.token_late != 0 && index % static_cast<uint32_t>(o.token_late) == 0 && g_game_thread.asked != nullptr;
      if (late_token) token = g_game_thread.asked;  // the game thread asked for it a frame ago
      else g_sl.new_token(token, &index);
      if (g_sl.reflex_sleep != nullptr) g_sl.reflex_sleep(*token);
      if (o.bare_sl) g_game_thread.Next(index + 1);
      // The camera of this frame is the one after the sleep, as in a game: what the simulation marker stands for.
      QueryPerformanceCounter(&now);
      t = static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart);
      if (g_sl.marker != nullptr) g_sl.marker(sl::PCLMarker::eSimulationStart, *token);
      if (g_sl.marker != nullptr) g_sl.marker(sl::PCLMarker::eSimulationEnd, *token);
      if (g_sl.marker != nullptr) g_sl.marker(sl::PCLMarker::eRenderSubmitStart, *token);
    }

    const UINT i = swap->GetCurrentBackBufferIndex();
    Frame& f = frames[i];
    if (fence->GetCompletedValue() < f.fence_value) {
      fence->SetEventOnCompletion(f.fence_value, fence_event);
      WaitForSingleObject(fence_event, 2000);
    }
    f.allocator->Reset();
    list->Reset(f.allocator.Get(), nullptr);

    D3D12_RESOURCE_BARRIER to_write[] = {Transition(scene.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                         Transition(motion.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                         Transition(depth.Get(), READ, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
    list->ResourceBarrier(3, to_write);
    const float background[4] = {0.05f * bright, 0.06f * bright, 0.08f * bright, 1.0f};
    list->ClearRenderTargetView(rtv(BUFFERS), background, 0, nullptr);
    const float still_motion[4] = {0, 0, 0, 0};
    list->ClearRenderTargetView(rtv(BUFFERS + 1), still_motion, 0, nullptr);
    list->ClearDepthStencilView(dsv_heap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, o.mirrored_depth ? 1.0f - 1.0f : 1.0f, 0, 0, nullptr);
    // A turning camera: columns every 10 degrees around it, far away, each in one of six colours. Its time is this frame's, as a game's simulation has it.
    const float yaw = Yaw(o, t);
    const float vfov = 1.0f, focal = static_cast<float>(rh) * 0.5f / std::tan(vfov * 0.5f);
    static float yaw_before = yaw;
    constexpr float ORBIT = 3.5f;
    if (o.world) {
      const float constants[8] = {static_cast<float>(rw), static_cast<float>(rh), yaw, yaw_before, std::tan(vfov * 0.5f), ORBIT, o.mirrored_depth ? 1.0f : 0.0f, 0.0f};
      const D3D12_VIEWPORT view{0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh), 0.0f, 1.0f};
      const D3D12_RECT all{0, 0, static_cast<LONG>(rw), static_cast<LONG>(rh)};
      const D3D12_CPU_DESCRIPTOR_HANDLE targets[2] = {rtv(BUFFERS), rtv(BUFFERS + 1)}, ds = dsv_heap->GetCPUDescriptorHandleForHeapStart();
      list->OMSetRenderTargets(2, targets, FALSE, &ds);
      list->RSSetViewports(1, &view);
      list->RSSetScissorRects(1, &all);
      list->SetGraphicsRootSignature(world_root.Get());
      list->SetPipelineState(world_pipeline.Get());
      list->SetGraphicsRoot32BitConstants(0, 8, constants, 0);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(3, 1, 0, 0);
      yaw_before = yaw;
    } else if (o.turn != 0.0f) {
      const int first = static_cast<int>(std::floor(yaw / 0.1745329f));
      for (int k = first - 7; k <= first + 8; ++k) {
        const float angle = static_cast<float>(k) * 0.1745329f - yaw;
        if (std::fabs(angle) > 1.4f) continue;
        const LONG x = static_cast<LONG>(static_cast<float>(rw) * 0.5f + focal * std::tan(angle));
        const D3D12_RECT r{std::clamp(x - 8L, 0L, static_cast<LONG>(rw)), 0, std::clamp(x + 8L, 0L, static_cast<LONG>(rw)), static_cast<LONG>(rh)};
        if (r.right <= r.left) continue;
        const int hue = ((k % 6) + 6) % 6;
        const float colour[4] = {hue == 0 || hue == 1 || hue == 5 ? 0.9f : 0.1f, hue == 1 || hue == 2 || hue == 3 ? 0.9f : 0.1f, hue == 3 || hue == 4 || hue == 5 ? 0.9f : 0.1f, 1.0f};
        list->ClearRenderTargetView(rtv(BUFFERS), colour, 1, &r);
      }
      const float pan[4] = {focal * (yaw - Yaw(o, t - 1.0 / o.fps)), 0, 0, 0};
      list->ClearRenderTargetView(rtv(BUFFERS + 1), pan, 0, nullptr);
    }
    // Still blocks behind, at middle depth.
    for (LONG y = box / 2; o.turn == 0.0f && y + box / 2 < static_cast<LONG>(rh); y += box * 2) {
      for (LONG x = box / 2; x + box / 2 < static_cast<LONG>(rw); x += box * 2) {
        const D3D12_RECT r{x, y, x + box / 2, y + box / 2};
        const float grey[4] = {0.3f * bright, 0.3f * bright, 0.3f * bright, 1.0f};
        list->ClearRenderTargetView(rtv(BUFFERS), grey, 1, &r);
        list->ClearDepthStencilView(dsv_heap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, o.mirrored_depth ? 1.0f - 0.8f : 0.8f, 0, 1, &r);
      }
    }
    // Moving boxes in front: motion points back to where each pixel was last frame, in pixels.
    for (UINT b = 0; b < BOXES && o.turn == 0.0f; ++b) {
      const float travel = std::fmod(static_cast<float>(count) * speed * (1.0f + 0.5f * b), static_cast<float>(rw + box));
      const LONG x = static_cast<LONG>(travel) - box;
      const LONG y = static_cast<LONG>(rh) * static_cast<LONG>(b + 1) / (BOXES + 1) - box / 2;
      const D3D12_RECT r{std::max(0L, x), y, std::min(static_cast<LONG>(rw), x + box), y + box};
      if (r.right <= r.left) continue;
      const float colour[4] = {(b == 0 ? 1.0f : 0.2f) * bright, (b == 1 ? 1.0f : 0.3f) * bright, (b >= 2 ? 1.0f : 0.2f) * bright, 1.0f};
      const float back_motion[4] = {-speed * (1.0f + 0.5f * b), 0, 0, 0};
      list->ClearRenderTargetView(rtv(BUFFERS), colour, 1, &r);
      list->ClearRenderTargetView(rtv(BUFFERS + 1), back_motion, 1, &r);
      list->ClearDepthStencilView(dsv_heap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, o.mirrored_depth ? 1.0f - 0.3f : 0.3f, 0, 1, &r);
    }
    D3D12_RESOURCE_BARRIER to_read[] = {Transition(scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ),
                                        Transition(motion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ),
                                        Transition(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, READ)};
    list->ResourceBarrier(3, to_read);

    if (g_sl.started && token != nullptr && !o.bare_sl) {
      sl::Resource depth_res(sl::ResourceType::eTex2d, depth.Get(), static_cast<uint32_t>(READ));
      sl::Resource motion_res(sl::ResourceType::eTex2d, motion.Get(), static_cast<uint32_t>(READ));
      sl::Resource hudless_res(sl::ResourceType::eTex2d, final_picture, static_cast<uint32_t>(READ));
      // DLSS through Streamline also gets its input (the render-size scene) and output (written as a UAV during the evaluate).
      sl::Resource input_res(sl::ResourceType::eTex2d, scene.Get(), static_cast<uint32_t>(READ));
      sl::Resource output_res(sl::ResourceType::eTex2d, upscaled.Get(), static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
      const sl::ResourceTag tags[] = {sl::ResourceTag(&depth_res, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent),
                                      sl::ResourceTag(&motion_res, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent),
                                      sl::ResourceTag(&hudless_res, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent),
                                      sl::ResourceTag(&input_res, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilPresent),
                                      sl::ResourceTag(&output_res, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilPresent)};
      const uint32_t tag_count = o.draw_hud && !o.hudless_too ? 2u : o.dlss == Options::Dlss::kSl ? 5u : 3u;
      const sl::Result tagged = g_sl.tag(*token, viewport, o.no_depth_tag ? tags + 1 : tags, o.no_depth_tag ? tag_count - 1 : tag_count, reinterpret_cast<sl::CommandBuffer*>(list.Get()));
      if (count < 3) Line("slSetTagForFrame: %d", static_cast<int>(tagged));
      sl::Constants c{};
      Identity(c.cameraViewToClip);
      Identity(c.clipToCameraView);
      Identity(c.clipToLensClip);
      Identity(c.clipToPrevClip);
      Identity(c.prevClipToClip);
      c.jitterOffset = {0, 0};
      c.mvecScale = {1.0f / static_cast<float>(rw), 1.0f / static_cast<float>(rh)};
      c.cameraPinholeOffset = {0, 0};
      c.cameraPos = {0, 0, 0};
      c.cameraUp = {0, 1, 0};
      c.cameraRight = {1, 0, 0};
      c.cameraFwd = {0, 0, 1};
      c.cameraNear = 0.1f;
      c.cameraFar = 1000.0f;
      c.cameraFOV = 1.0f;
      c.cameraAspectRatio = static_cast<float>(width) / static_cast<float>(height);
      c.motionVectorsInvalidValue = 0.0f;
      if (o.turn != 0.0f) {
        const float n = c.cameraNear, fp = c.cameraFar, ys = 1.0f / std::tan(vfov * 0.5f), xs = ys / c.cameraAspectRatio;
        if (o.world) c.cameraPos = {-ORBIT * std::sin(yaw), 0, -ORBIT * std::cos(yaw)};
        c.cameraRight = {std::cos(yaw), 0, -std::sin(yaw)};
        c.cameraFwd = {std::sin(yaw), 0, std::cos(yaw)};
        c.cameraViewToClip[0] = sl::float4(xs, 0, 0, 0);
        c.cameraViewToClip[1] = sl::float4(0, ys, 0, 0);
        c.cameraViewToClip[2] = sl::float4(0, 0, fp / (fp - n), 1);
        c.cameraViewToClip[3] = sl::float4(0, 0, -n * fp / (fp - n), 0);
        c.clipToCameraView[0] = sl::float4(1 / xs, 0, 0, 0);
        c.clipToCameraView[1] = sl::float4(0, 1 / ys, 0, 0);
        c.clipToCameraView[2] = sl::float4(0, 0, 0, -(fp - n) / (n * fp));
        c.clipToCameraView[3] = sl::float4(0, 0, 1, 1 / n);
      }
      c.depthInverted = o.mirrored_depth ? sl::Boolean::eTrue : sl::Boolean::eFalse;
      c.cameraMotionIncluded = sl::Boolean::eTrue;
      c.motionVectors3D = sl::Boolean::eFalse;
      c.reset = count == 0 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
      const sl::Result set = g_sl.constants(c, *token, viewport);
      if (count < 3) Line("slSetConstants: %d", static_cast<int>(set));
      if (!options_sent && !o.no_fg && g_sl.dlssg_options != nullptr) {
        sl::DLSSGOptions dlssg{};
        dlssg.mode = sl::DLSSGMode::eOn;
        dlssg.numFramesToGenerate = std::max(1u, o.frames_gen != 0 ? std::min(o.frames_gen, std::max(gen_max, 1u)) : gen_max);
        dlssg.numBackBuffers = BUFFERS;
        dlssg.mvecDepthWidth = rw;
        dlssg.mvecDepthHeight = rh;
        dlssg.colorWidth = width;
        dlssg.colorHeight = height;
        dlssg.colorBufferFormat = format;
        dlssg.mvecBufferFormat = DXGI_FORMAT_R16G16_FLOAT;
        dlssg.depthBufferFormat = DXGI_FORMAT_R32_FLOAT;
        dlssg.hudLessBufferFormat = format;
        Line("slDLSSGSetOptions on, %u per real frame: %d", dlssg.numFramesToGenerate, static_cast<int>(g_sl.dlssg_options(viewport, dlssg)));
        options_sent = true;
      }
    }

    // DLSS: the render-size scene in, the window-size picture out.
    if (dlss) {
      const D3D12_RESOURCE_BARRIER to_uav = Transition(upscaled.Get(), READ, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->ResourceBarrier(1, &to_uav);
      bool done = false;
      if (o.dlss == Options::Dlss::kSl && g_sl.started && token != nullptr) {
        const sl::BaseStructure* inputs[] = {&viewport};
        const sl::Result r = g_sl.evaluate(sl::kFeatureDLSS, *token, inputs, 1, reinterpret_cast<sl::CommandBuffer*>(list.Get()));
        if (count < 3 || (r != sl::Result::eOk && dlss_failed < 3)) Line("slEvaluateFeature(DLSS): %d", static_cast<int>(r));
        done = r == sl::Result::eOk;
      } else if (o.dlss == Options::Dlss::kNgx && ngx_ready && (!o.shared_ngx || count >= 60)) {
        if (ngx_handle == nullptr) {
          NVSDK_NGX_DLSS_Create_Params create{};
          create.Feature.InWidth = rw;
          create.Feature.InHeight = rh;
          create.Feature.InTargetWidth = width;
          create.Feature.InTargetHeight = height;
          create.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_MaxQuality;
          create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                                        (o.hdr10 || o.fp16 ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0);
          const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(ngx_list, 1, 1, &ngx_handle, ngx_params, &create);
          Line("NGX CreateFeature(DLSS): 0x%08x", static_cast<unsigned>(r));
          if (NVSDK_NGX_FAILED(r)) {
            ngx_handle = nullptr;
            ngx_ready = false;
          }
        }
        if (ngx_handle != nullptr) {
          NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
          eval.Feature.pInColor = scene.Get();
          eval.Feature.pInOutput = upscaled.Get();
          eval.pInDepth = depth.Get();
          eval.pInMotionVectors = motion.Get();
          eval.InRenderSubrectDimensions = {rw, rh};
          eval.InReset = count == 0 ? 1 : 0;
          eval.InMVScaleX = 1.0f;
          eval.InMVScaleY = 1.0f;
          const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(ngx_list, ngx_handle, ngx_params, &eval);
          if (count < 3 || (NVSDK_NGX_FAILED(r) && dlss_failed < 3)) Line("NGX EvaluateFeature(DLSS): 0x%08x", static_cast<unsigned>(r));
          done = !NVSDK_NGX_FAILED(r);
        }
      }
      ++(done ? dlss_ok : dlss_failed);
      const D3D12_RESOURCE_BARRIER to_copy = Transition(upscaled.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->ResourceBarrier(1, &to_copy);
    } else {
      const D3D12_RESOURCE_BARRIER to_copy = Transition(scene.Get(), READ, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->ResourceBarrier(1, &to_copy);
    }
    ID3D12Resource* const finished = o.layer_hud ? picture.Get() : back[i].Get();
    const D3D12_RESOURCE_BARRIER to_dest = Transition(finished, o.layer_hud ? READ : D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &to_dest);
    list->CopyResource(finished, final_picture);
    D3D12_RESOURCE_BARRIER after_copy[] = {Transition(final_picture, D3D12_RESOURCE_STATE_COPY_SOURCE, READ),
                                           Transition(finished, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    list->ResourceBarrier(2, after_copy);
    if (o.layer_hud) {
      const D3D12_RESOURCE_BARRIER to_layer = Transition(layer.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET);
      list->ResourceBarrier(1, &to_layer);
      const float transparent[4] = {};
      list->ClearRenderTargetView(rtv(BUFFERS + 3), transparent, 0, nullptr);
    }
    if (o.bare_sl && o.token_early != 0 && g_sl.started && count % o.token_early == 0) {
      sl::FrameToken* next = nullptr;
      const uint32_t index = static_cast<uint32_t>(count) + 1;
      g_sl.new_token(next, &index);
    }
    // The HUD: on the screen only.
    const D3D12_RECT hud{16, 16, 16 + hud_box, 16 + hud_box / 3};
    const float hud_colour[4] = {0.9f * bright, 0.9f * bright, 0.2f * bright, 1.0f};
    if (o.draw_hud) {
      const auto x = [&](LONG v) { return 2.0f * static_cast<float>(v) / static_cast<float>(width) - 1.0f; };
      const auto y = [&](LONG v) { return 1.0f - 2.0f * static_cast<float>(v) / static_cast<float>(height); };
      const float constants[8] = {x(hud.left), y(hud.top), x(hud.right), y(hud.bottom), hud_colour[0], hud_colour[1], hud_colour[2], 1.0f};
      const D3D12_VIEWPORT viewport_hud{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
      const D3D12_RECT all{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
      const D3D12_CPU_DESCRIPTOR_HANDLE target = rtv(o.layer_hud ? BUFFERS + 3 : i);
      if (o.hdr_hud) {
        D3D12_CPU_DESCRIPTOR_HANDLE srv = hdr_heap->GetCPUDescriptorHandleForHeapStart();
        if (count == 0) {
          device->CreateShaderResourceView(final_picture, nullptr, srv);
          srv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
          device->CreateShaderResourceView(hdr.Get(), nullptr, srv);
        }
        const D3D12_RESOURCE_BARRIER to_own = Transition(hdr.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &to_own);
        const D3D12_CPU_DESCRIPTOR_HANDLE own = rtv(BUFFERS + 2);
        ID3D12DescriptorHeap* heaps[] = {hdr_heap.Get()};
        list->OMSetRenderTargets(1, &own, FALSE, nullptr);
        list->RSSetViewports(1, &viewport_hud);
        list->RSSetScissorRects(1, &all);
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(hdr_root.Get());
        list->SetGraphicsRootDescriptorTable(1, hdr_heap->GetGPUDescriptorHandleForHeapStart());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->SetPipelineState(hdr_in.Get());
        list->DrawInstanced(3, 1, 0, 0);
        const auto piece = [&](ID3D12PipelineState* how, float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
          const float c[8] = {x0, y0, x1, y1, r, g, b, a};
          list->SetPipelineState(how);
          list->SetGraphicsRoot32BitConstants(0, 8, c, 0);
          list->DrawInstanced(6, 1, 0, 0);
        };
        // Smoke far away in the scenery, every 20 degrees around: it moves over the screen as the camera turns.
        for (int k = 0; k < 18; ++k) {
          const float a = std::remainder(static_cast<float>(k) * 0.34906585f - yaw, 6.2831853f);
          if (std::fabs(a) > 1.2f) continue;
          const float at = std::tan(a) / (std::tan(vfov * 0.5f) * static_cast<float>(width) / static_cast<float>(height));
          piece(hdr_smoke.Get(), at - 0.06f, 0.1f, at + 0.06f, 0.5f, 1.5f, 1.5f, 1.6f, 0.7f);
        }
        piece(hdr_alpha.Get(), constants[0], constants[1], constants[2], constants[3], 6.0f, 6.0f, 0.2f, 1.0f);
        if (o.hdr_mixed) {
          for (int k = 0; k < 18; ++k) {
            const float a = std::remainder(static_cast<float>(k) * 0.34906585f + 0.17f - yaw, 6.2831853f);
            if (std::fabs(a) > 1.2f) continue;
            const float at = std::tan(a) / (std::tan(vfov * 0.5f) * static_cast<float>(width) / static_cast<float>(height));
            piece(hdr_alpha.Get(), at - 0.02f, -0.35f, at + 0.02f, -0.28f, 5.0f, 0.1f, 5.0f, 1.0f);
          }
          if (std::fmod(t, 4.0) > 3.0) piece(hdr_smoke.Get(), -1.0f, -1.0f, 1.0f, 1.0f, 0.4f, 0.0f, 0.0f, 0.5f);
        }
        piece(hdr_added.Get(), 0.6f, -0.9f, 0.9f, -0.8f, 0.2f, 3.0f, 0.2f, 0.8f);
        piece(hdr_alpha.Get(), -0.9f, -0.9f, -0.5f, -0.75f, 0.1f, 0.1f, 4.0f, 0.9f);
        const D3D12_RESOURCE_BARRIER own_done = Transition(hdr.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ);
        list->ResourceBarrier(1, &own_done);
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->SetPipelineState(hdr_out.Get());
        list->DrawInstanced(3, 1, 0, 0);
      } else {
      list->OMSetRenderTargets(1, &target, FALSE, nullptr);
      list->RSSetViewports(1, &viewport_hud);
      list->RSSetScissorRects(1, &all);
      list->SetGraphicsRootSignature(hud_root.Get());
      list->SetPipelineState(hud_pipeline.Get());
      list->SetGraphicsRoot32BitConstants(0, 8, constants, 0);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(o.hud_vertices, 1, 0, 0);
      }
      if (o.merge_hud) {
        const auto decoys = [&] {
          const D3D12_RESOURCE_BARRIER in[] = {Transition(decoy_picture.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET), Transition(decoy_layer.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET)};
          list->ResourceBarrier(2, in);
          const float normals[4] = {0.5f, 0.5f, 1.0f, 0.0f}, none[4] = {};
          list->ClearRenderTargetView(rtv(BUFFERS + 4), normals, 0, nullptr);
          list->ClearRenderTargetView(rtv(BUFFERS + 5), none, 0, nullptr);
          const D3D12_RESOURCE_BARRIER out[] = {Transition(decoy_picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ), Transition(decoy_layer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ)};
          list->ResourceBarrier(2, out);
        };
        if (count % 2 == 0) decoys();
        const D3D12_RESOURCE_BARRIER to_merge[] = {Transition(layer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ), Transition(picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ),
                                                   Transition(picture.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET)};
        for (const D3D12_RESOURCE_BARRIER& b : to_merge) list->ResourceBarrier(1, &b);
        const D3D12_CPU_DESCRIPTOR_HANDLE onto = rtv(BUFFERS + 2), screen = rtv(i);
        ID3D12DescriptorHeap* heaps[] = {merge_heap.Get()};
        list->OMSetRenderTargets(1, &onto, FALSE, nullptr);
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(merge_root.Get());
        list->SetGraphicsRootDescriptorTable(0, merge_heap->GetGPUDescriptorHandleForHeapStart());
        list->SetPipelineState(blend_pipeline.Get());
        list->DrawInstanced(3, 1, 0, 0);
        const D3D12_RESOURCE_BARRIER to_screen[] = {Transition(picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ),
                                                    Transition(back[i].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET)};
        list->ResourceBarrier(2, to_screen);
        list->OMSetRenderTargets(1, &screen, FALSE, nullptr);
        list->SetPipelineState(show_pipeline.Get());
        list->DrawInstanced(3, 1, 0, 0);
        if (count % 2 != 0) decoys();
      } else if (o.layer_hud) {
        // One barrier call each, in Witcher 3's order.
        const D3D12_RESOURCE_BARRIER merge[] = {Transition(back[i].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                                Transition(picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ),
                                                Transition(layer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ)};
        for (const D3D12_RESOURCE_BARRIER& b : merge) list->ResourceBarrier(1, &b);
        const D3D12_CPU_DESCRIPTOR_HANDLE screen = rtv(i);
        ID3D12DescriptorHeap* heaps[] = {merge_heap.Get()};
        list->OMSetRenderTargets(1, &screen, FALSE, nullptr);
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(merge_root.Get());
        list->SetPipelineState(merge_pipeline.Get());
        list->SetGraphicsRootDescriptorTable(0, merge_heap->GetGPUDescriptorHandleForHeapStart());
        list->DrawInstanced(3, 1, 0, 0);
      }
    } else {
      list->ClearRenderTargetView(rtv(i), hud_colour, 1, &hud);
    }

    if (late_token) {
      const uint32_t index = static_cast<uint32_t>(count);
      g_sl.new_token(token, &index);
    }
    const D3D12_RESOURCE_BARRIER to_present = Transition(back[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    list->ResourceBarrier(1, &to_present);
    list->Close();
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (g_sl.started && token != nullptr) {
      if (g_sl.marker != nullptr) g_sl.marker(sl::PCLMarker::eRenderSubmitEnd, *token);
      if (g_sl.marker != nullptr) g_sl.marker(sl::PCLMarker::ePresentStart, *token);
    }
    // Vsync off, as games with frame generation run; the frame rate is held by Reflex or the wait above.
    hr = swap->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (g_sl.started && token != nullptr && g_sl.marker != nullptr) g_sl.marker(sl::PCLMarker::ePresentEnd, *token);
    if (FAILED(hr)) {
      Line("Present: 0x%08lx", hr);
      ok = false;
      break;
    }
    queue->Signal(fence.Get(), fence_next);
    f.fence_value = fence_next++;
    ++count;
    ++presents_this_second;
  }

  queue->Signal(fence.Get(), fence_next);
  fence->SetEventOnCompletion(fence_next, fence_event);
  WaitForSingleObject(fence_event, 5000);
  Line("end: %s, %llu real frames, most DLSS-G presented per frame %u", g_quit ? "stopped by the user" : ok ? "ran to the end" : "stopped on an error", count,
       presented_seen);
  if (dlss) Line("DLSS evaluated %llu ok, %llu failed", dlss_ok, dlss_failed);
  // A game lets go of NGX before it quits.
  if (ngx_handle != nullptr) Line("NGX ReleaseFeature: 0x%08x", static_cast<unsigned>(NVSDK_NGX_D3D12_ReleaseFeature(ngx_handle)));
  if (ngx_params != nullptr) NVSDK_NGX_D3D12_DestroyParameters(ngx_params);
  if (o.dlss == Options::Dlss::kNgx) Line("NGX Shutdown1: 0x%08x", static_cast<unsigned>(NVSDK_NGX_D3D12_Shutdown1(ngx_device)));
  // A game shuts Streamline down before it quits; without it Streamline's own teardown fails fast (0xC0000409) as the process ends.
  if (g_sl.started) {
    const auto shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(g_sl.module, "slShutdown"));
    if (shutdown != nullptr) {
      swap.Reset();
      swap1.Reset();
      Line("slShutdown: %d", static_cast<int>(shutdown()));
    }
  }
  Line("exit");
  if (g_log != nullptr) std::fclose(g_log);
  // 5: the user closed the window or pressed Esc, which stops a whole stack sweep (tools\stack_sweep.ps1), not only this case.
  ExitProcess(g_quit ? 5 : ok ? 0 : 4);
}
