// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
#include "mouse.h"

#include <cwchar>
#include <string>

namespace hsf::reflex2 {

Mouse g_input;

void Mouse::start(const wchar_t* folder) {
    if (tried_) return;
    tried_ = true;
    wchar_t name[64];
    swprintf_s(name, kMouseMappingFormat, static_cast<unsigned long>(GetCurrentProcessId()));
    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(MouseShared), name);
    const bool existed = mapping_ && GetLastError() == ERROR_ALREADY_EXISTS;
    auto* const s = mapping_ ? static_cast<MouseShared*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MouseShared))) : nullptr;
    if (!s) {
        logf(Log::error, "the mouse reader's shared memory could not be made (%lu)", GetLastError());
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        return;
    }
    if (!existed || s->magic != kMouseMagic || s->version != kMouseVersion) {
        ZeroMemory(s, sizeof(MouseShared));
        s->version = kMouseVersion;
        s->magic = kMouseMagic;
    }
    s->quit = 0;
    shared_ = s;
    // A reader started by an earlier load of HSF in this game process may still run: use it.
    if (existed && s->reader_pid) {
        if (const HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(s->reader_pid))) {
            const bool running = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
            CloseHandle(p);
            if (running) return;
        }
    }
    const std::wstring exe = std::wstring(folder) + L"\\hsf-dlssg-helper64.exe";
    std::wstring command = L"\"" + exe + L"\" " + kMouseArgument + L" " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        logf(Log::error, "the mouse reader (HSF_streamline\\hsf-dlssg-helper64.exe) did not start (%lu): only the game's camera is followed", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    logf(Log::info, "mouse reader started, pid %lu", pi.dwProcessId);
}

// The block stays mapped: the late-latch thread may still be reading it, and it is 64 bytes. The reader ends by itself.
void Mouse::stop() {
    if (shared_) shared_->quit = 1;
}

bool Mouse::alive() {
    if (!shared_) return false;
    const int64_t beat = shared_->heartbeat, now = qpc_now();
    if (beat != last_beat_) {
        last_beat_ = beat;
        last_beat_qpc_ = now;
    }
    return beat > 0 && qpc_ms(now - last_beat_qpc_) < 1000.0;
}

}  // namespace hsf::reflex2
