// Which of the core's two users holds NVIDIA's NGX and AMD's FSR in this process: the DLSS views module
// (engine/dlss_views.h, Sim-QVFR's own games) or the upscaler service (engine/upscale_service.h, a mod's). The thin NGX
// and FSR layers (ngx_dlss.h, fsr_upscale.h) keep one state per process, so only one may start, use and shut them
// down: whichever claims first holds them until it releases them at its end; the other is refused and says so.
// Header-only: each module that compiles it has its own flag, so it guards the users inside one module (the core); a
// game mod's DLL with its own copy of the DLSS views has its own (not guarded against the core's).
#pragma once

#include <atomic>

namespace simqvfr::upscaler_owner {

enum Owner { kNone = 0, kDlssViews = 1, kService = 2 };

inline std::atomic<int>& holder_slot() {
    static std::atomic<int> holder{kNone};
    return holder;
}

// True: `who` holds them now (it did already, or no one did). False: another does (`other` set to it).
inline bool claim(int who, int* other = nullptr) {
    int expected = kNone;
    if (holder_slot().compare_exchange_strong(expected, who) || expected == who) return true;
    if (other) *other = expected;
    return false;
}

// `who` lets them go (nothing when another holds them).
inline void release(int who) {
    int expected = who;
    holder_slot().compare_exchange_strong(expected, kNone);
}

inline int holder() {
    return holder_slot().load();
}

inline const char* name(int owner) {
    return owner == kDlssViews ? "the core's own DLSS views (a game Sim-QVFR runs itself)"
           : owner == kService ? "the upscaler service (a mod's)"
                               : "no one";
}

}  // namespace simqvfr::upscaler_owner
