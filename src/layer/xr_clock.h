// The runtime's clock (XrTime) against ours (QueryPerformanceCounter in ns, as std::chrono::steady_clock on MSVC and
// the layer's QPC times), for frame latency: a slot's display time less its frame's start needs both in one clock.
// Through XR_KHR_win32_convert_performance_counter_time: on the instance when the game asks for it, or added by the
// layer (xr_layer.cpp) only when the runtime lists it and frame generation is on. Without it, latency is unknown
// (logged so), never guessed.
#pragma once

#include <cstdint>

#include "xr.h"  // (windows.h with the platform types first)

namespace simqvfr::layer::xr_clock {

// QueryPerformanceCounter's value in ns, computed as MSVC's steady_clock does (so the two agree to the ns).
inline int64_t qpc_ns(int64_t ticks) {
    static const int64_t frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<int64_t>(f.QuadPart);
    }();
    return (ticks / frequency) * 1'000'000'000 + (ticks % frequency) * 1'000'000'000 / frequency;
}
inline int64_t qpc_ns() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return qpc_ns(t.QuadPart);
}

// After the instance is made: `enabled` the extension on it (the game's or the layer's); its function from `gipa`.
void install(XrInstance instance, PFN_xrGetInstanceProcAddr gipa, bool enabled);
void uninstall();
bool known();
// The runtime's XrTime less qpc_ns() at the same instant (refreshed at most once a second); false: unknown.
bool offset(int64_t& ns);
// A time of ours (qpc_ns / steady_clock ns) in the runtime's clock; false: unknown.
inline bool to_xr(int64_t ourNs, int64_t& xr) {
    int64_t o = 0;
    if (!offset(o))
        return false;
    xr = ourNs + o;
    return true;
}

}  // namespace simqvfr::layer::xr_clock
