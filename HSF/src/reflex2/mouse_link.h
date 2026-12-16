#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// Memory shared between the add-on (inside the game) and the mouse reader (hsf-dlssg-helper64.exe --mouse, mouse_reader.cpp).
//
// Raw-input registration is per process: if the add-on registered a raw-input mouse window inside the game, the game's own registration would be replaced and the
// game would stop seeing the mouse. So a small process of its own registers instead (RIDEV_INPUTSINK, never in the foreground) and adds every relative mouse motion
// to two counters here, at the moment Windows delivers it. It does not read the keyboard, keeps nothing and sends nothing anywhere.
// It also notes when a stick of a controller is away from the middle, for controllers that are not in XInput (pad_sticks.h).
#include <cstdint>

namespace hsf::reflex2 {

constexpr uint32_t kMouseMagic = 0x4D465348u;  // "HSFM"
constexpr uint32_t kMouseVersion = 3;

struct alignas(64) MouseShared {
    uint32_t magic;
    uint32_t version;
    volatile int64_t acc_x;      // running sum of relative raw mouse counts (right = +)
    volatile int64_t acc_y;      // (down = +)
    volatile int64_t heartbeat;  // raised by the reader every 100 ms
    volatile int32_t reader_pid;
    volatile int32_t quit;       // set to 1 by the add-on to stop the reader
    volatile int64_t pad_qpc;    // when a stick was last away from the middle (QPC); renewed every 100 ms while it is held still
    volatile int32_t pad_kind;   // the last such controller: pads::Kind + 1
    volatile int32_t right_x;    // where that controller's right stick is now (-32768 to 32767, 0 in the middle)
    volatile int32_t right_y;
    int32_t unused[1];
};

// Name of the file mapping; %lu is the game's process id.
constexpr const wchar_t* kMouseMappingFormat = L"Local\\HSF.Reflex2.Mouse.%lu";
constexpr const wchar_t* kMouseArgument = L"--mouse";

}  // namespace hsf::reflex2
