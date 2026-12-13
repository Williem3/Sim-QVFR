// The scripted size sweep ([experiment] size_sweep=<seconds per step>, development builds only): a game-agnostic test
// service of the core. Once a session composes, the focus box and the focus density walk a fixed table (the headset
// menu's smallest and largest box, densities from its least to 400%, the launch's own values last), each applied
// exactly as a headset-menu change is (layer/live_ini.cpp live_apply, in memory: nothing written to the ini), held for
// the given seconds; then the launch's values come back. It starts again in each new session. Pure: the table and the
// stepping by a clock the caller gives (tests/size_sweep_test.cpp).
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "qvfr_settings.h"

namespace simqvfr {

struct SizeSweepStep {
    int focusPercent = 0, focusHeightPercent = 0, densityPercent = 0;
    bool operator==(const SizeSweepStep& o) const {
        return focusPercent == o.focusPercent && focusHeightPercent == o.focusHeightPercent &&
               densityPercent == o.densityPercent;
    }
};

// The table: the menu's ranges (kFocusPercent, kFocusHeightPercent, kFocusDensity), distinct steps, the launch's
// values (clamped into those ranges) last. A step equal to the launch's is left out before it.
inline std::vector<SizeSweepStep> size_sweep_table(const SizeSweepStep& launch) {
    const int fMin = kFocusPercent.min, fMax = kFocusPercent.max;
    const int hMin = kFocusHeightPercent.min, hMax = kFocusHeightPercent.max;
    const int dMin = kFocusDensity.min, dMax = kFocusDensity.max;
    const SizeSweepStep fixed[] = {
        {fMin, hMin, 100},  // the smallest box the menu allows
        {25, 25, 100},
        {35, 35, 200},
        {50, 40, 100},      // wider than tall
        {30, 45, 150},      // taller than wide
        {25, 25, dMax},     // the menu's largest density
        {35, 35, dMin},     // its least
        {fMax, hMax, 100},  // the largest box
        {40, 30, 300},
    };
    SizeSweepStep last = launch;
    last.focusPercent = std::clamp(last.focusPercent, fMin, fMax);
    last.focusHeightPercent = std::clamp(last.focusHeightPercent, hMin, hMax);
    last.densityPercent = std::clamp(last.densityPercent, dMin, dMax);
    std::vector<SizeSweepStep> t;
    for (const SizeSweepStep& s : fixed)
        if (!(s == last) && std::find(t.begin(), t.end(), s) == t.end())
            t.push_back(s);
    t.push_back(last);
    return t;
}

// The stepping, by composed time: tick(now, composed) once a frame says which step to apply now (-1: none). The
// first frame that composed the game's views applies step 0; each later step comes once the one before has been held
// its full seconds of composed frames (a frame counts the time since the frame before, at most kSizeSweepFrameMs, and
// only when both composed: a loading screen or a gap holds the clock, so steps never fire back to back). After the last
// step's hold, finished() is true once (the launch's values come back). A settings change during the sweep re-applies
// the current step (reapply()); a session's end before the last hold says to restore (session_end()).
inline constexpr uint64_t kSizeSweepFrameMs = 100;
class SizeSweep {
public:
    void configure(int secondsPerStep, const std::vector<SizeSweepStep>& table) {
        holdMs_ = secondsPerStep > 0 ? static_cast<uint64_t>(secondsPerStep) * 1000 : 0;
        table_ = table;
        reset();
    }
    bool on() const { return holdMs_ > 0 && !table_.empty(); }
    void reset() {
        started_ = done_ = finishedPending_ = false;
        next_ = 0;
        heldMs_ = lastMs_ = 0;
        current_ = -1;
    }
    int tick(uint64_t nowMs, bool composed) {
        if (!on() || done_)
            return -1;
        if (!composed) {
            lastMs_ = 0;  // (no time counts until the next composed frame, and from it)
            return -1;
        }
        if (!started_) {
            started_ = true;
            lastMs_ = nowMs;
            heldMs_ = 0;
            next_ = 1;
            current_ = 0;
            return 0;
        }
        if (lastMs_ && nowMs > lastMs_)
            heldMs_ += std::min(nowMs - lastMs_, kSizeSweepFrameMs);
        lastMs_ = nowMs;
        if (heldMs_ < holdMs_)
            return -1;
        heldMs_ = 0;
        if (next_ < table_.size()) {
            current_ = static_cast<int>(next_);
            return static_cast<int>(next_++);
        }
        finishedPending_ = true;
        return -1;
    }
    // True once, when the last step's hold is over.
    bool finished() {
        if (!finishedPending_ || done_)
            return false;
        done_ = true;
        current_ = -1;
        return true;
    }
    // The step to apply again after a settings change (-1: none running).
    int reapply() const { return done_ ? -1 : current_; }
    // A session's end: true when a step is in effect (the launch's values to apply again); the sweep is over for the
    // session.
    bool session_end() {
        const bool restore = started_ && !done_;
        done_ = true;
        current_ = -1;
        return restore;
    }
    bool running() const { return started_ && !done_; }
    bool done() const { return done_; }
    int current() const { return current_; }
    const std::vector<SizeSweepStep>& table() const { return table_; }

private:
    uint64_t holdMs_ = 0, heldMs_ = 0, lastMs_ = 0;
    std::vector<SizeSweepStep> table_;
    size_t next_ = 0;
    int current_ = -1;
    bool started_ = false, done_ = false, finishedPending_ = false;
};

}  // namespace simqvfr
