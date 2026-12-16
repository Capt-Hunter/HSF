// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// See mouse_reader.h.
#include "mouse_reader.h"

#include <windows.h>

#include <cstdlib>
#include <cwchar>

#include "mouse_link.h"

namespace hsf::reflex2 {
namespace {

MouseShared* g_shared = nullptr;
HWND g_hwnd = nullptr;

void OnInput(HRAWINPUT handle) {
    alignas(8) BYTE buffer[sizeof(RAWINPUT) + 64];
    UINT size = sizeof(buffer);
    if (GetRawInputData(handle, RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return;
    const RAWINPUT* ri = reinterpret_cast<const RAWINPUT*>(buffer);
    if (ri->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri->data.mouse;
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;  // pen tablets, remote desktop: not relative counts
    if (m.lLastX) InterlockedExchangeAdd64(&g_shared->acc_x, m.lLastX);
    if (m.lLastY) InterlockedExchangeAdd64(&g_shared->acc_y, m.lLastY);
}

LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INPUT:
        OnInput(reinterpret_cast<HRAWINPUT>(lp));
        break;  // DefWindowProc still has to run for WM_INPUT
    case WM_TIMER:
        InterlockedIncrement64(&g_shared->heartbeat);
        if (g_shared->quit) DestroyWindow(hwnd);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int RunMouseReader(const wchar_t* game_pid) {
    const DWORD parent = static_cast<DWORD>(wcstoul(game_pid, nullptr, 10));
    const HANDLE game = parent ? OpenProcess(SYNCHRONIZE, FALSE, parent) : nullptr;
    if (!game) return 2;
    wchar_t name[64];
    swprintf_s(name, kMouseMappingFormat, static_cast<unsigned long>(parent));
    const HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!mapping) return 3;
    g_shared = static_cast<MouseShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MouseShared)));
    if (!g_shared || g_shared->magic != kMouseMagic || g_shared->version != kMouseVersion) return 4;

    // Mouse events are handled the moment they arrive; this keeps them from waiting behind other work.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HsfReflex2Mouse";
    if (!RegisterClassW(&wc)) return 5;
    // A hidden top-level window that is never shown: RIDEV_INPUTSINK needs a target window.
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"HSF mouse reader", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return 6;
    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01;  // generic desktop
    device.usUsage = 0x02;      // mouse
    device.dwFlags = RIDEV_INPUTSINK;
    device.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) return 7;

    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->reader_pid), static_cast<LONG>(GetCurrentProcessId()));
    SetTimer(g_hwnd, 1, 100, nullptr);
    // Ends with the game, whether or not HSF said so first.
    for (;;) {
        const DWORD woke = MsgWaitForMultipleObjects(1, &game, FALSE, INFINITE, QS_ALLINPUT);
        if (woke == WAIT_OBJECT_0 || woke == WAIT_FAILED) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->reader_pid), 0);
                return 0;
            }
            DispatchMessageW(&msg);
        }
    }
    return 0;
}

}  // namespace hsf::reflex2
