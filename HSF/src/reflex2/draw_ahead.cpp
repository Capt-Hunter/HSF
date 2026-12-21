// See draw_ahead.h.
#include "draw_ahead.h"

#include "camera.h"
#include "common.h"
#include "lead_book.h"
#include "mouse.h"
#include "settings.h"

#include <windows.h>
#include <MinHook.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace hsf::reflex2::draw_ahead {
namespace {

using GetData = decltype(&GetRawInputData);
GetData g_get = nullptr;
void* g_target = nullptr;
std::atomic<bool> g_on{false};
std::atomic<int> g_inside{0};

// What the warp says (Warped).
std::atomic<float> g_radians{0.0f};
std::atomic<int64_t> g_cover{0}, g_ready{0};
std::atomic<bool> g_front{false};  // the game is in front and shows no cursor (Tick)

std::mutex g_mutex;  // the rest
LeadBook g_book;
struct Given {
    uintptr_t handle = 0;
    int64_t at = 0;
    LONG add = 0;
} g_given[16];  // a game may read a report twice: it is told the same
int g_next = 0;
RAWINPUTHEADER g_header{};  // of the last real report
int64_t g_read_at = 0, g_posted_at = 0;
bool g_posted = false;
uint32_t g_serial = 0;
// For the log.
uint64_t g_reports = 0, g_led = 0, g_empty = 0;
double g_lead_sum = 0.0;
int64_t g_lead_most = 0, g_log_at = 0;

// HSF's own report in the game's queue: no handle of Windows' looks like this (user handles fit in 32 bits).
constexpr uintptr_t kOwn = sizeof(void*) == 8 ? uintptr_t(0x48534600ull) << 32 : uintptr_t(0);
bool own_handle(uintptr_t h) { return sizeof(void*) == 8 && (h >> 40) == (kOwn >> 40) && kOwn; }

// ReShade looks at the mouse messages too; what it reads the game does not get.
bool from_reshade(void* caller) {
    thread_local void* last = nullptr;
    thread_local bool is = false;
    if (caller != last) {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(caller), &module);
        is = module && GetProcAddress(module, "ReShadeRegisterAddon") != nullptr;
        last = caller;
    }
    return is;
}

int64_t wanted(int64_t now) {
    const int64_t f = qpc_freq(), cover = g_cover;
    if (!g_on || !g_settings.enabled || !g_settings.draw_ahead || !g_front || now - g_ready > f / 4 || cover < f / 1000 || cover > f / 10) return 0;
    constexpr int64_t window_ms = 12;
    int64_t x0, y0, x1, y1;
    bool known = false;
    if (!camera::mouse_at(now - window_ms * f / 1000, x0, y0, &known) || !known || !camera::mouse_at(now, x1, y1)) return 0;
    LeadRules rules;
    rules.radians = g_radians;
    rules.ahead_ms = qpc_ms(cover);
    return LeadTarget(rules, double(x1 - x0), double(window_ms), g_book.Lent());
}

// Under g_mutex: the counts to add to a report the game reads now.
LONG lend(int64_t now) {
    const int64_t before = g_book.Lent(), add = g_book.Take(wanted(now));
    if (add) camera::record_lead(now, before, g_book.Lent());
    g_lead_sum += std::fabs(double(g_book.Lent()));
    g_lead_most = std::max<int64_t>(g_lead_most, std::llabs(g_book.Lent()));
    g_led += g_book.Lent() != 0;
    return LONG(add);
}

UINT read(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header, void* caller) {
    const uintptr_t h = reinterpret_cast<uintptr_t>(handle);
    if (own_handle(h)) {
        const UINT bytes = command == RID_HEADER ? sizeof(RAWINPUTHEADER) : sizeof(RAWINPUT);
        if (!size || header != sizeof(RAWINPUTHEADER) || (command != RID_HEADER && command != RID_INPUT)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return UINT(-1);
        }
        if (!data) {
            *size = bytes;
            return 0;
        }
        if (*size < bytes) {
            *size = bytes;
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return UINT(-1);
        }
        RAWINPUT r{};
        std::lock_guard<std::mutex> lock(g_mutex);
        r.header = g_header;
        r.header.dwSize = sizeof(RAWINPUT);
        if (command == RID_INPUT && !from_reshade(caller)) {
            Given* given = nullptr;
            for (Given& g : g_given)
                if (g.handle == h) given = &g;
            if (!given) {
                given = &g_given[g_next = (g_next + 1) % int(std::size(g_given))];
                *given = {h, qpc_now(), lend(qpc_now())};
                g_posted = false;
                ++g_empty;
            }
            r.data.mouse.lLastX = given->add;
        }
        std::memcpy(data, &r, bytes);
        return bytes;
    }
    const UINT got = g_get(handle, command, data, size, header);
    if (!g_on || command != RID_INPUT || !data || got == UINT(-1) || got < sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) return got;
    auto* r = static_cast<RAWINPUT*>(data);
    if (r->header.dwType != RIM_TYPEMOUSE || (r->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) || from_reshade(caller)) return got;
    const int64_t now = qpc_now();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const Given& g : g_given)
        if (g.handle == h && now - g.at < qpc_freq() / 20) {
            r->data.mouse.lLastX += g.add;
            return got;
        }
    g_header = r->header;
    g_read_at = now;
    ++g_reports;
    const LONG add = lend(now);
    g_given[g_next = (g_next + 1) % int(std::size(g_given))] = {h, now, add};
    r->data.mouse.lLastX += add;
    return got;
}

UINT WINAPI on_get_raw_input_data(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header) {
    ++g_inside;
    const UINT got = read(handle, command, data, size, header, _ReturnAddress());
    --g_inside;
    return got;
}

// The window that gets the game's mouse reports.
HWND mouse_window() {
    RAWINPUTDEVICE devices[16];
    UINT count = 16;
    const UINT n = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
    HWND window = nullptr;
    bool found = false;
    for (UINT i = 0; n != UINT(-1) && i < n; ++i)
        if (devices[i].usUsagePage == 1 && devices[i].usUsage == 2) window = devices[i].hwndTarget, found = true;
    if (!found) return nullptr;
    if (!window) {  // whatever has the focus
        GUITHREADINFO info{sizeof(info)};
        if (GetGUIThreadInfo(0, &info)) window = info.hwndFocus ? info.hwndFocus : info.hwndActive;
    }
    DWORD process = 0;
    if (window) GetWindowThreadProcessId(window, &process);
    return process == GetCurrentProcessId() ? window : nullptr;
}

}  // namespace

void Start() {
    if (!g_settings.draw_ahead || g_target || sizeof(void*) != 8) return;
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    void* const target = user ? reinterpret_cast<void*>(GetProcAddress(user, "GetRawInputData")) : nullptr;
    const MH_STATUS init = MH_Initialize();
    if (!target || (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) ||
        MH_CreateHook(target, reinterpret_cast<void*>(&on_get_raw_input_data), reinterpret_cast<void**>(&g_get)) != MH_OK || MH_EnableHook(target) != MH_OK) {
        logf(Log::warning, "draw ahead: GetRawInputData could not be hooked, off");
        return;
    }
    g_target = target;
    g_on = true;
    logf(Log::info, "draw ahead: on (to the side, mouse only)");
}

void Stop() {
    if (!g_target) return;
    g_on = false;
    MH_DisableHook(g_target);
    MH_RemoveHook(g_target);
    g_target = nullptr;
    for (int i = 0; i < 50 && g_inside; ++i) Sleep(1);
}

void Warped(float radians_per_count, int64_t cover, bool ready) {
    if (!g_on || !ready || cover <= 0 || cover > qpc_freq() / 5) return;
    const int64_t before = g_cover;
    g_cover = before ? before + (cover - before) / 16 : cover;
    g_radians = radians_per_count;
    g_ready = qpc_now();
}

void Tick(int64_t now) {
    if (!g_on) return;
    const int64_t f = qpc_freq();
    static int64_t looked = 0;
    if (now - looked > f / 125) {
        looked = now;
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        CURSORINFO cursor{};
        cursor.cbSize = sizeof(cursor);
        const bool shown = GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING) && cursor.hCursor;
        g_front = process == GetCurrentProcessId() && !shown;
    }
    HWND window = nullptr;
    uintptr_t handle = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_log_at) g_log_at = now;
        if (now - g_log_at > 10 * f) {
            if (g_reports)
                logf(Log::info, "draw ahead, last 10 s: the game read %llu mouse reports, %llu with a lead; %.1f counts on average, %lld at most (%.4f degrees a count, the warp has "
                     "%.1f ms to cover); %llu empty reports to take it back, %lld counts lent now", (unsigned long long)g_reports, (unsigned long long)g_led,
                     g_led ? g_lead_sum / double(g_led) : 0.0, (long long)g_lead_most, double(g_radians.load()) * 57.29578, qpc_ms(g_cover.load()), (unsigned long long)g_empty,
                     (long long)g_book.Lent());
            g_reports = g_led = g_empty = 0;
            g_lead_sum = 0.0;
            g_lead_most = 0;
            g_log_at = now;
        }
        // A report on its way takes it back by itself.
        if (!g_book.Lent() || now - g_read_at < f * 4 / 1000 || (g_posted && now - g_posted_at < f / 20) || wanted(now) == g_book.Lent()) return;
        g_posted = true;
        g_posted_at = now;
        handle = kOwn | uintptr_t(++g_serial);
        window = mouse_window();
    }
    if (window) PostMessageW(window, WM_INPUT, RIM_INPUT, static_cast<LPARAM>(handle));
}

}  // namespace hsf::reflex2::draw_ahead
