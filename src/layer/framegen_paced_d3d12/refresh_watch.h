// The D3D12 paced frame generator and a change of the headset's refresh while a session runs. pace.h and automatic.h
// (shared with the D3D11 engine) keep the shortest period they ever saw, so that a runtime reporting twice the period for
// a late application doesn't halve the pace. After a change to a longer period (120 Hz to 80 Hz) the same rule counts a
// refresh as two slots: the game runs at the full refresh and 2x is lost (tests/framegen_paced_d3d12_test.cpp
// refresh_change measures which changes do). Seen from outside: the reported period stays off the pace's for
// kLastingNs of refreshes that really came at it, then a fresh Pace starts with its slots counted on, so the frames in
// flight keep their order. A whole multiple of the pace's period (2x, 3x) is also what a runtime reports while it shows
// us every other refresh for a while (SteamVR's motion smoothing, a late presenter): that one restarts only when the
// runtime itself says its display runs at the new rate (XR_FB_display_refresh_rate). Plain arithmetic.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include "layer/framegen_paced/pace.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

class RefreshWatch {
  public:
    static constexpr double kOff = 0.03;   // the reported period this far from the pace's: another refresh
    static constexpr double kSame = 0.02;  // ... within this of the one before: the same one
    static constexpr double kStep = 0.10;  // a refresh whose display time stepped by the period, give or take this
    static constexpr int64_t kLastingNs = 2'000'000'000;  // of refreshes at the new period: lasting, not a late stretch

    // Once a refresh of ours: the period the runtime reported, its display time's step from the refresh before (0 not
    // known) and the pace's period now. True once the new period lasted; `to` is it.
    bool refresh(int64_t reported, int64_t stepNs, int64_t paced, int64_t& to) {
        if (reported <= 0 || paced <= 0 || std::llabs(reported - paced) <= (int64_t)(kOff * (double)paced)) {
            candidate_ = seenNs_ = 0;  // the pace's own (a single odd one starts over)
            if (reported > 0) steady_ = reported;
            return false;
        }
        if (!candidate_ || std::llabs(reported - candidate_) > (int64_t)(kSame * (double)candidate_)) {
            candidate_ = reported;
            seenNs_ = 0;
        }
        // A missed or late refresh (its step two periods) is not counted, nor does it start the count over.
        if (stepNs > 0 && std::llabs(stepNs - reported) <= (int64_t)(kStep * (double)reported)) seenNs_ += stepNs;
        if (seenNs_ < kLastingNs) return false;
        to = candidate_;
        candidate_ = seenNs_ = 0;
        return true;
    }
    int64_t candidate() const { return candidate_; }
    int64_t seen_ns() const { return seenNs_; }
    // The last period the runtime and the pace agreed on (0 none yet): what a change is measured against, since the
    // pace's own period after one may already be wrong (120 to 80 Hz: 6.25 ms).
    int64_t steady() const { return steady_; }

  private:
    int64_t candidate_ = 0, seenNs_ = 0, steady_ = 0;
};

// `to` is 2, 3, ... times `paced`, within RefreshWatch::kOff.
inline bool whole_multiple(int64_t to, int64_t paced) {
    if (to <= 0 || paced <= 0) return false;
    const double n = std::round((double)to / (double)paced);
    return n >= 2 && std::fabs((double)to - n * (double)paced) <= RefreshWatch::kOff * (double)to;
}
// What a lasting period `to` does to a pace at `paced`. `rateHz`: the runtime's own display rate now
// (xrGetDisplayRefreshRateFB), 0 not known. A ratio that isn't whole (1.5, 1.6, 1.67) restarts: a runtime that shows
// us fewer refreshes still steps by whole refreshes, which RefreshWatch doesn't count at such a period.
enum class RefreshChange { Restart, Unconfirmed };
inline RefreshChange judge_refresh(int64_t to, int64_t paced, double rateHz) {
    if (!whole_multiple(to, paced)) return RefreshChange::Restart;
    const bool confirmed = rateHz > 0 && std::fabs(1e9 / rateHz - (double)to) <= RefreshWatch::kOff * (double)to;
    return confirmed ? RefreshChange::Restart : RefreshChange::Unconfirmed;
}

// A fresh pace at the refresh for display time `time` with `period`, its slots counted on from `pace`'s. Returns the
// shift to add to every slot index the frames in flight hold. `lastDue` (in `pace`'s slots, 0 none) is the last due slot
// handed to the game: the next frame is due after it. `every` the game's slots a frame now.
inline int64_t restart_pace(framegen_paced::Pace& pace, int64_t time, int64_t period, int64_t lastDue, int every) {
    using framegen_paced::Pace;
    const int64_t before = pace.now().index;
    // Its slots start kHeadroom on, so a frame in flight (a few slots behind now at most) keeps an index above 0, which
    // reads as "none" (a frame's `before`, `ready`).
    constexpr int64_t kHeadroom = 64;
    const int64_t back = std::min<int64_t>(kHeadroom, std::max<int64_t>(1, time / std::max<int64_t>(1, period) - 1));
    Pace fresh;
    fresh.tick(time - back * period, period);
    const int64_t shift = fresh.tick(time, period).index - before;
    // With a frame handed out already (lastDue), at least one frame is started on the fresh pace and given to no one,
    // and more until the next one would be due after that frame: the game's next frame is due later than every frame in
    // flight, and it waits `every` slots from now (a fresh pace would let it in at once: twice in one refresh).
    if (lastDue > 0) {
        const int64_t last = lastDue + shift;
        while (fresh.start(every).due < last) continue;  // (each start moves the pace's own due slot on: it ends)
    }
    pace = fresh;
    return shift;
}

// A frame of the old pace in the new one's slots (restart_pace's shift). 0 reads as "none" and stays so; a slot that
// would reach 0 or below is 1, the oldest one there is.
inline void shift_frame(framegen_paced::Pace::Frame& f, int64_t shift) {
    f.slot = std::max<int64_t>(1, f.slot + shift);
    f.due = std::max<int64_t>(1, f.due + shift);
    if (f.before) f.before = std::max<int64_t>(1, f.before + shift);
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
