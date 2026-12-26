#pragma once
// HSF's own: the sticks of a controller that does not go through XInput, from its raw HID report. Xbox pads, Steam Input and DS4Windows all show up in XInput, which
// camera.cpp asks by itself. A PlayStation pad that a game reads directly does not.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace hsf::reflex2::pads {

// -32768 to 32767, 0 in the middle. Up or down does not matter here.
struct Sticks {
    int lx = 0, ly = 0, rx = 0, ry = 0;
};

enum class Kind : uint8_t { other, playstation, switch_pro };

inline Kind kind_of(uint32_t vid, uint32_t pid) {
    if (vid == 0x054C && (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0 || pid == 0x0CE6 || pid == 0x0DF2)) return Kind::playstation;  // DualShock 4, its dongle, DualSense, Edge
    if (vid == 0x057E && pid == 0x2009) return Kind::switch_pro;
    return Kind::other;
}

// False: not a report with sticks that is known here; the caller then goes by the pad's own description.
inline bool decode(Kind kind, const uint8_t* r, size_t size, Sticks& s) {
    if (kind == Kind::playstation) {
        // 0x01: over USB, and over Bluetooth until a game asks for more. 0x11 (DualShock 4) and 0x31 (DualSense): the full reports over Bluetooth.
        const size_t at = size < 5 ? 0 : r[0] == 0x01 ? 1 : r[0] == 0x11 ? 3 : r[0] == 0x31 ? 2 : 0;
        if (!at || size < at + 4) return false;
        const auto axis = [&](size_t i) { return (int(r[at + i]) - 128) * 256; };
        s = {axis(0), axis(1), axis(2), axis(3)};
        return true;
    }
    if (kind == Kind::switch_pro && size >= 12 && r[0] == 0x30) {
        // Two 12-bit values in three bytes for each stick. The middle differs a little from pad to pad, and the end is near 1400.
        const auto axis = [](int v) { return std::clamp((v - 2048) * 20, -32768, 32767); };
        s = {axis(r[6] | (r[7] & 15) << 8), axis(r[7] >> 4 | r[8] << 4), axis(r[9] | (r[10] & 15) << 8), axis(r[10] >> 4 | r[11] << 4)};
        return true;
    }
    return false;
}

// A pad that is not known by name: what its own description calls X/Y and Z/Rz. On some pads Z and Rz are triggers, which rest at the end and not in the
// middle, so a pair counts only after both were seen in the middle in one report.
struct PairGate {
    bool ready = false;
    bool pass(int& a, int& b) {
        if (std::abs(a) < 4000 && std::abs(b) < 4000) ready = true;
        if (!ready) a = b = 0;
        return ready;
    }
};

}  // namespace hsf::reflex2::pads
