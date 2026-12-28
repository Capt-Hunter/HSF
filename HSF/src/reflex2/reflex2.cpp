// See reflex2.h.
#include "reflex2.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "../hsf_log.h"
#include "common.h"
#include "feed.h"
#include "camera.h"
#include "draw_ahead.h"
#include "flow_camera.h"
#include "hud_capture.h"
#include "mouse.h"
#include "settings.h"
#include "warp.h"

namespace hsf::reflex2 {

Settings g_settings;

namespace {

wchar_t g_ini[MAX_PATH] = L"";
wchar_t g_helper[MAX_PATH] = L"";
bool g_started = false;
std::atomic<bool> g_hooked{false};  // the hooks hand over, and the mouse is read
constexpr const wchar_t* DLL = L"nvngx_latewarp.dll";
std::mutex g_lock;  // the three below
bool g_paused = false;
Status::State g_playing = Status::WAITING;
char g_why[256] = "";
bool g_hud_moves = false;

std::wstring FolderOf(HMODULE module) {
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(module, path, MAX_PATH);
    const std::wstring p = path;
    const size_t slash = p.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
}
bool Holds(const std::wstring& folder, const wchar_t* file) {
    return !folder.empty() && GetFileAttributesW((folder + L"\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// NGX looks for the DLL only where the game's Streamline told it to as the game started: its own folder (tried with the stand-in game: next to the game's exe, or in
// HSF_streamline, NGX answers 0xBAD0000B). So that folder when it holds DLSS files, else the loaded nvngx_dlss.dll's, unless that is NVIDIA's own store (the NVIDIA
// App's override), else the game's.
std::wstring DllFolder() {
    if (const HMODULE streamline = GetModuleHandleW(L"sl.interposer.dll")) {
        const std::wstring folder = FolderOf(streamline);
        if (Holds(folder, L"nvngx_dlss.dll") || Holds(folder, L"nvngx_dlssg.dll") || Holds(folder, L"nvngx_dlssd.dll")) return folder;
    }
    for (const wchar_t* name : {L"nvngx_dlss.dll", L"nvngx_dlssd.dll", L"nvngx_dlssg.dll"}) {
        const HMODULE module = GetModuleHandleW(name);
        if (module == nullptr) continue;
        const std::wstring folder = FolderOf(module);
        if (folder.find(L"\\NVIDIA\\NGX\\") == std::wstring::npos && folder.find(L"\\DriverStore\\") == std::wstring::npos) return folder;
    }
    return FolderOf(nullptr);
}

float ReadFloat(const wchar_t* key, float otherwise) {
    wchar_t text[32] = L"";
    GetPrivateProfileStringW(L"HSF", key, L"", text, 32, g_ini);
    const float value = text[0] != L'\0' ? static_cast<float>(_wtof(text)) : 0.f;
    return value > 0.0005f && value < 3.f ? value : otherwise;
}

}  // namespace

std::wstring dll_folder() { return DllFolder(); }

// nvngx_latewarp.dll from HSF_streamline, copied to where NGX looks (DllFolder), so the player can keep it with HSF's other files. NGX takes the DLL only
// from the folders the game named when it started NGX (tried in the stand-in game: in HSF_streamline itself NGX answers 0xBAD0000B). A copy already
// there, the game's own included, is never replaced. Each folder is tried once a run. True when the DLL is there now.
bool bring_dll() {
    static std::mutex lock;
    static std::wstring tried;
    std::lock_guard<std::mutex> guard(lock);
    const std::wstring folder = DllFolder();
    if (Holds(folder, DLL)) return true;
    if (folder.empty() || _wcsicmp(folder.c_str(), tried.c_str()) == 0) return false;
    tried = folder;
    std::wstring home = g_ini;
    const size_t slash = home.find_last_of(L'\\');
    if (slash == std::wstring::npos) return false;
    home = home.substr(0, slash) + L"\\HSF_streamline";
    if (!Holds(home, DLL)) return false;
    const std::wstring from = home + L"\\" + DLL, to = folder + L"\\" + DLL;
    if (CopyFileW(from.c_str(), to.c_str(), TRUE)) {
        logf(Log::info, "nvngx_latewarp.dll copied from HSF_streamline to where NGX looks for it: %ls", folder.c_str());
        return true;
    }
    logf(Log::error, "nvngx_latewarp.dll could not be copied from HSF_streamline to %ls (error %lu); put it there by hand", folder.c_str(), GetLastError());
    return false;
}

void logf(Log level, const char* fmt, ...) {
    char text[1024];
    const int prefix = std::snprintf(text, sizeof(text), "Reflex 2: %s", level == Log::error ? "ERROR: " : "");
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text + prefix, sizeof(text) - size_t(prefix), fmt, args);
    va_end(args);
    hsflog::Write(hsflog::HSF, text);
}

void save_sensitivity() {
    wchar_t text[32];
    swprintf_s(text, L"%.6g", double(g_settings.sens_yaw));
    WritePrivateProfileStringW(L"HSF", L"Reflex2MouseYaw", text, g_ini);
    swprintf_s(text, L"%.6g", double(g_settings.sens_pitch));
    WritePrivateProfileStringW(L"HSF", L"Reflex2MousePitch", text, g_ini);
    WritePrivateProfileStringW(L"HSF", L"Reflex2MouseInvert", g_settings.invert_y ? L"1" : L"0", g_ini);
}

namespace {
std::wstring ExeName() {
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* slash = wcsrchr(path, L'\\');
    return slash ? slash + 1 : path;
}
}  // namespace

bool load_flow_camera(float& yaw, float& pitch, int& delay_ms) {
    wchar_t exe[MAX_PATH] = L"";
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowExe", L"", exe, MAX_PATH, g_ini);
    if (exe[0] == L'\0' || _wcsicmp(exe, ExeName().c_str()) != 0) return false;
    wchar_t text[32] = L"";
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowYaw", L"", text, 32, g_ini);
    yaw = static_cast<float>(_wtof(text));
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowPitch", L"", text, 32, g_ini);
    pitch = static_cast<float>(_wtof(text));
    delay_ms = static_cast<int>(GetPrivateProfileIntW(L"HSF", L"Reflex2FlowDelay", 0, g_ini));
    // Signed degrees per count; a sensible mouse turns well under 3 degrees and over 0.0005 per count.
    const auto fine = [](float v) { return std::fabs(v) > 0.0005f && std::fabs(v) < 3.f; };
    return fine(yaw) && fine(pitch);
}

void save_flow_camera(float yaw, float pitch, int delay_ms) {
    wchar_t text[32];
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowExe", ExeName().c_str(), g_ini);
    swprintf_s(text, L"%.6g", double(yaw));
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowYaw", text, g_ini);
    swprintf_s(text, L"%.6g", double(pitch));
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowPitch", text, g_ini);
    swprintf_s(text, L"%d", delay_ms);
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowDelay", text, g_ini);
}

float load_flow_view() {
    wchar_t text[MAX_PATH] = L"";
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowExe", L"", text, MAX_PATH, g_ini);
    if (text[0] == L'\0' || _wcsicmp(text, ExeName().c_str()) != 0) return 0.0f;
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowView", L"", text, 32, g_ini);
    return static_cast<float>(_wtof(text));
}

void save_flow_view(float degrees) {
    wchar_t text[32];
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowExe", ExeName().c_str(), g_ini);
    swprintf_s(text, L"%.4g", double(degrees));
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowView", text, g_ini);
}

bool load_flow_stick(float& yaw, float& pitch, int& model, int& delay_ms) {
    wchar_t exe[MAX_PATH] = L"";
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowExe", L"", exe, MAX_PATH, g_ini);
    if (exe[0] == L'\0' || _wcsicmp(exe, ExeName().c_str()) != 0) return false;
    wchar_t text[32] = L"";
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowStickYaw", L"", text, 32, g_ini);
    yaw = static_cast<float>(_wtof(text));
    GetPrivateProfileStringW(L"HSF", L"Reflex2FlowStickPitch", L"", text, 32, g_ini);
    pitch = static_cast<float>(_wtof(text));
    model = static_cast<int>(GetPrivateProfileIntW(L"HSF", L"Reflex2FlowStickModel", -1, g_ini));
    delay_ms = static_cast<int>(GetPrivateProfileIntW(L"HSF", L"Reflex2FlowStickDelay", 0, g_ini));
    // Full push for a millisecond is 1000 units: a stick turns well under 10 and over 0.0001 degrees per millisecond.
    const auto fine = [](float v) { return std::fabs(v) > 1e-7f && std::fabs(v) < 1e-2f; };
    // The up and down turn may be unmeasured (0).
    return fine(yaw) && (pitch == 0.0f || fine(pitch)) && model >= 0 && model < camera::kStickCurves * camera::kStickRamps;
}

void save_flow_stick(float yaw, float pitch, int model, int delay_ms) {
    wchar_t text[32];
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowExe", ExeName().c_str(), g_ini);
    swprintf_s(text, L"%.6g", double(yaw));
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowStickYaw", text, g_ini);
    swprintf_s(text, L"%.6g", double(pitch));
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowStickPitch", text, g_ini);
    swprintf_s(text, L"%d", model);
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowStickModel", text, g_ini);
    swprintf_s(text, L"%d", delay_ms);
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowStickDelay", text, g_ini);
    WritePrivateProfileStringW(L"HSF", L"Reflex2FlowStickCurve", nullptr, g_ini);  // an earlier test build's
}

void Start(const wchar_t* ini_path, const wchar_t* helper_folder) {
    wcscpy_s(g_ini, ini_path);
    wcscpy_s(g_helper, helper_folder);
    g_settings.sens_yaw = ReadFloat(L"Reflex2MouseYaw", g_settings.sens_yaw);
    g_settings.sens_pitch = ReadFloat(L"Reflex2MousePitch", g_settings.sens_pitch);
    g_settings.invert_y = GetPrivateProfileIntW(L"HSF", L"Reflex2MouseInvert", 0, g_ini) != 0;
    // Test only (tests/d3d12_scene.cpp): hidden, never written. Degrees every picture is turned by, with no pause for menus.
    wchar_t turn[16] = L"";
    GetPrivateProfileStringW(L"HSF", L"Reflex2TestTurn", L"0", turn, 16, g_ini);
    g_settings.test_yaw = static_cast<float>(_wtof(turn));  // 0.001: no turn to see, only the pauses go
    g_settings.ngx_front_door = GetPrivateProfileIntW(L"HSF", L"Reflex2NgxFrontDoor", 1, g_ini) != 0;
    g_settings.see_through_hud = GetPrivateProfileIntW(L"HSF", L"Reflex2SeeThroughHud", 0, g_ini) != 0;
    g_settings.fg_newest_mouse = GetPrivateProfileIntW(L"HSF", L"Reflex2FgNewestMouse", 0, g_ini) != 0;
    g_settings.stand_out = GetPrivateProfileIntW(L"HSF", L"Reflex2StandOut", 0, g_ini) != 0;
    g_settings.keep_ngx_loaded = GetPrivateProfileIntW(L"HSF", L"Reflex2KeepNgx", 1, g_ini) != 0;
    g_settings.hud_pair = GetPrivateProfileIntW(L"HSF", L"Reflex2HudPair", 1, g_ini) != 0;
    g_settings.hud_pieces = GetPrivateProfileIntW(L"HSF", L"Reflex2HudPieces", 1, g_ini) != 0;
    g_settings.hud_finder = GetPrivateProfileIntW(L"HSF", L"Reflex2HudFinder", 1, g_ini) != 0;
    g_settings.draw_ahead = GetPrivateProfileIntW(L"HSF", L"Reflex2DrawAhead", 0, g_ini) != 0;
    g_settings.bend = GetPrivateProfileIntW(L"HSF", L"Reflex2Bend", 0, g_ini) != 0;
    g_settings.hud_safety_net = GetPrivateProfileIntW(L"HSF", L"Reflex2HudSafetyNet", 1, g_ini) != 0;
    g_settings.warp_brake = GetPrivateProfileIntW(L"HSF", L"Reflex2Brake", 1, g_ini) != 0;
    g_settings.character_memory = GetPrivateProfileIntW(L"HSF", L"Reflex2CharacterMemory", 1, g_ini) != 0;
    g_settings.bring_depth = GetPrivateProfileIntW(L"HSF", L"Reflex2BringDepth", 1, g_ini) != 0;
    g_settings.hud_hold = GetPrivateProfileIntW(L"HSF", L"Reflex2HudHold", 1, g_ini) != 0;
    g_settings.camera_check = std::clamp(int(GetPrivateProfileIntW(L"HSF", L"Reflex2CameraCheck", 1, g_ini)), 0, 2);
    hooks::remember_features();
    g_started = true;
}

void SetEnabled(bool on) {
    if (!g_started || on == g_settings.enabled) return;
    if (on && !g_hooked) {
        g_hooked = true;
        hooks::start();
        g_input.start(g_helper);
        draw_ahead::Start();
    }
    g_settings.enabled = on;
    logf(Log::info, on ? "on" : "off");
}

void SetFrameGeneration(bool wanted) { g_settings.fg_wanted = wanted; }

void Stop() {
    g_settings.enabled = false;
    if (!g_hooked) return;
    draw_ahead::Stop();
    hooks::stop();
    g_input.stop();
    g_warp.stop();
}

namespace {
// HSF's own Streamline route: frame generation is on, so the warp runs on every picture DLSS-G sends out (BringPresent) and not at finish_effects.
std::atomic<bool> g_bring_shown{false};

// `warp`: runs the warp on this picture.
template <typename Fn>
void present_at(Fn&& warp, const char* hold) {
    if (!g_hooked) return;
    if (hold) {
        if (!g_settings.enabled) return;
        std::lock_guard<std::mutex> lock(g_lock);
        g_paused = false;
        g_playing = Status::WAITING;
        std::snprintf(g_why, sizeof(g_why), "%s", hold);
        return;
    }
    warp();
    if (!g_settings.enabled) return;
    const WarpStatus w = g_warp.status();
    // With frame generation some pictures go out as they are (a cut, a hitch), so running holds for a second.
    static int64_t warped_at = 0;
    if (w.warping) warped_at = qpc_now();
    hud::AtPresent(w.warping && w.hud_source == HudSource::none);
    // Why it warps or not, each time that changes (numbers in it aside), at most every 2 s.
    static char logged[256] = "";
    static int64_t logged_at = 0;
    if (std::strncmp(logged, w.state, 24) != 0 && ms_since(logged_at) > 2000.0) {
        logged_at = qpc_now();
        strcpy_s(logged, w.state);
        logf(Log::info, "now %s", w.state);
    }
    static int64_t hud_still_at = 0;
    if (w.warping && w.hud_source != HudSource::none) hud_still_at = qpc_now();
    std::lock_guard<std::mutex> lock(g_lock);
    g_paused = w.paused;
    if (w.paused) {
        if (g_why[0] == 0) strcpy_s(g_why, "close this menu and turn the camera");
        return;
    }
    g_playing = ms_since(warped_at) < 1000.0 ? Status::RUNNING : w.latewarp_error != 0 ? Status::FAILED : Status::WAITING;
    std::snprintf(g_why, sizeof(g_why), "%s", w.state);
    if (w.warping) g_hud_moves = ms_since(hud_still_at) > 3000.0;
}
}  // namespace

void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swap) {
    present_at([&] { g_warp.on_present(queue, swap); }, nullptr);
}

void BringFrame(reshade::api::command_queue* queue, reshade::api::device* dev, uint64_t back_buffer, uint32_t back_buffer_state, void* native_queue,
                void* motion, void* depth, const float scale[2], bool depth_inverted, uint32_t index, void* ngx_device, bool frame_generation,
                const uint32_t area[4]) {
    if (!g_hooked || !dev || !back_buffer) return;
    if (g_settings.enabled) {
        g_warp.note_ngx_device(static_cast<ID3D12Device*>(ngx_device));
        g_warp.frame_shown(index);
        const D3D12_RESOURCE_DESC desc = reinterpret_cast<ID3D12Resource*>(back_buffer)->GetDesc();
        flowcam::Frame(reinterpret_cast<ID3D12Device*>(dev->get_native()), static_cast<ID3D12CommandQueue*>(native_queue), static_cast<ID3D12Resource*>(motion),
                       static_cast<ID3D12Resource*>(depth), scale, depth_inverted, index, uint32_t(desc.Width), desc.Height, area);
    }
    if (g_settings.enabled && depth && frame_generation)
        g_warp.bring_depth(static_cast<ID3D12CommandQueue*>(native_queue), static_cast<ID3D12Resource*>(depth), depth_inverted, index, area);
    g_bring_shown = frame_generation;
    // With frame generation the pictures are warped after ReShade drew its overlay onto the frame: the frame as it is now, for the overlay layer.
    // ReShade's queued work (the effects) was flushed just before this call (hsf_addon.cpp Reflex2BringFrame).
    if (frame_generation && g_settings.enabled)
        g_warp.overlay_before(static_cast<ID3D12CommandQueue*>(native_queue), reinterpret_cast<ID3D12Resource*>(back_buffer), back_buffer_state);
    if (!frame_generation) present_at([&] { g_warp.on_frame(queue, dev, back_buffer, back_buffer_state); }, nullptr);
}

void BringPresent(void* native_swap_chain, void* present_queue, bool generating) {
    if (!g_hooked || !native_swap_chain || !g_bring_shown.load()) return;
    using Microsoft::WRL::ComPtr;
    // DLSS-G switched on: what the warp counts as frame generation running. The NGX hook may see DLSS-G's evaluations too; this does not depend on it.
    if (generating) hooks::g_info.fg_qpc = qpc_now();
    {
        // Every 5 s: how many pictures come through here, and whether DLSS-G's picture markers come on the same thread (the warp groups pictures by them).
        static int64_t since = 0;
        static uint64_t pictures = 0, while_on = 0, named = 0, markers_before = 0;
        ++pictures;
        if (generating) ++while_on;
        if (hooks::picture_named()) ++named;
        if (!since) since = qpc_now();
        if (ms_since(since) >= 5000.0) {
            const uint64_t markers = hooks::g_info.shown_markers.load();
            logf(Log::info, "last 5 s on DXGI's swap chain under Streamline: %llu pictures (%llu while DLSS-G is on), %llu with DLSS-G's picture marker on their own thread; "
                 "%llu such markers in all, the last on thread %u; this present on thread %lu", (unsigned long long)pictures, (unsigned long long)while_on,
                 (unsigned long long)named, (unsigned long long)(markers - markers_before), hooks::g_info.shown_thread.load(), GetCurrentThreadId());
            markers_before = markers;
            pictures = while_on = named = 0;
            since = qpc_now();
        }
    }
    present_at(
        [&] {
            ComPtr<IDXGISwapChain3> swap;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Device> device;
            ComPtr<ID3D12Resource> back_buffer;
            HRESULT hr[4] = {E_FAIL, E_FAIL, E_FAIL, E_FAIL};
            IUnknown* const unknown = static_cast<IUnknown*>(native_swap_chain);
            hr[0] = unknown->QueryInterface(IID_PPV_ARGS(&swap));
            // The queue DXGI made the swap chain with; asked of the swap chain where HSF did not see it made.
            if (present_queue) hr[1] = static_cast<IUnknown*>(present_queue)->QueryInterface(IID_PPV_ARGS(&queue));
            else if (swap) hr[1] = swap->GetDevice(IID_PPV_ARGS(&queue));
            if (queue) hr[2] = queue->GetDevice(IID_PPV_ARGS(&device));
            if (swap) hr[3] = swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back_buffer));
            if (!swap || !queue || !device || !back_buffer) {
                // Said once per kind of failure; the warp's state says it too, so the menu does not keep an older one.
                static HRESULT said[4] = {S_OK, S_OK, S_OK, S_OK};
                if (std::memcmp(said, hr, sizeof(hr)) != 0) {
                    std::memcpy(said, hr, sizeof(hr));
                    logf(Log::error, "DXGI's swap chain under Streamline: swap chain 0x%08lX, queue 0x%08lX (%s), device 0x%08lX, back buffer 0x%08lX: not warped",
                         hr[0], hr[1], present_queue ? "the one it was made with" : "asked of the swap chain", hr[2], hr[3]);
                }
            }
            g_warp.on_native_frame(queue.Get(), device.Get(), back_buffer.Get(), D3D12_RESOURCE_STATE_PRESENT);
        },
        nullptr);
}
void BringOverlaysDrawn(reshade::api::effect_runtime* runtime) {
    if (!g_hooked || !runtime || !g_bring_shown.load() || !g_settings.enabled) return;
    reshade::api::command_queue* const queue = runtime->get_command_queue();
    if (!queue) return;
    // ReShade's overlay drawing first, then HSF's copy of the result on its own list. ReShade puts the back buffer back to PRESENT once it has drawn it.
    queue->flush_immediate_command_list();
    g_warp.overlay_after(reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()), reinterpret_cast<ID3D12Resource*>(runtime->get_current_back_buffer().handle),
                         D3D12_RESOURCE_STATE_PRESENT);
}

void RegisterEvents() { hud::RegisterEvents(); }
void OnDestroySwapchain(reshade::api::swapchain* swap) {
    if (g_hooked) g_warp.on_destroy_swapchain(swap);
}
void OnDestroyDevice(reshade::api::device* dev) {
    if (g_hooked) g_warp.on_destroy_device(dev);
}
void OnInitCommandList(reshade::api::command_list* list) {
    if (g_hooked) g_warp.on_init_command_list(list);
}
void CaptureWithHud(void* native_d3d12_list, uint64_t texture, uint32_t d3d12_state, uint32_t width, uint32_t height) {
    if (!g_hooked || !native_d3d12_list || !texture) return;
    g_warp.capture_with_hud(static_cast<ID3D12GraphicsCommandList*>(native_d3d12_list), reinterpret_cast<ID3D12Resource*>(texture),
                            d3d12_state, width, height);
}

Status Snapshot() {
    Status s;
    if (!g_started) return s;
    // The file is looked for every 2 s: the menu asks every frame while it is open.
    static std::wstring folder;
    static bool found = false;
    static int64_t looked = 0;
    if (ms_since(looked) > 2000.0) {
        looked = qpc_now();
        folder = DllFolder();
        found = GetModuleHandleW(DLL) != nullptr || Holds(folder, DLL) || bring_dll();
    }
    wcsncpy_s(s.folder, folder.c_str(), _TRUNCATE);
    if (!found) {
        s.state = Status::NO_DLL;
        return s;
    }
    if (!g_settings.enabled) {
        s.state = Status::OFF;
        return s;
    }
    std::lock_guard<std::mutex> lock(g_lock);
    s.playing = g_playing;
    s.hud_moves = g_hud_moves;
    s.state = g_paused ? Status::PAUSED : g_playing;
    std::snprintf(s.why, sizeof(s.why), "%s", g_why);
    return s;
}

}  // namespace hsf::reflex2
