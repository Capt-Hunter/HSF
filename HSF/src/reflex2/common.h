#pragma once
// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// Small helpers shared by every part of the Reflex 2 warp.
#include <windows.h>

#include <cstdint>

namespace hsf::reflex2 {

inline int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
inline int64_t qpc_freq() {
    static const int64_t f = [] {
        LARGE_INTEGER t;
        QueryPerformanceFrequency(&t);
        return t.QuadPart;
    }();
    return f;
}
inline double qpc_ms(int64_t ticks) { return double(ticks) * 1000.0 / double(qpc_freq()); }
// Milliseconds since a QPC time stamp (a very large number when the stamp is 0).
inline double ms_since(int64_t stamp) { return stamp ? qpc_ms(qpc_now() - stamp) : 1e12; }

enum class Log { error = 1, warning = 2, info = 3, debug = 4 };
// Writes to HSF.log, after "Reflex 2: ".
void logf(Log level, const char* fmt, ...);

}  // namespace hsf::reflex2
