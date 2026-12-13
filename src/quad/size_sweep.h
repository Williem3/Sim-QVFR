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

// The stepping: start() at the session's first composed frame, then tick(now) each frame says which step is due (-1:
// none new). Step i is due at start + i x the hold; after the last step's hold, done.
class SizeSweep {
public:
    void configure(int secondsPerStep, const std::vector<SizeSweepStep>& table) {
        holdMs_ = secondsPerStep > 0 ? static_cast<uint64_t>(secondsPerStep) * 1000 : 0;
        table_ = table;
        reset();
    }
    bool on() const { return holdMs_ > 0 && !table_.empty(); }
    void reset() {
        started_ = done_ = false;
        next_ = 0;
        startMs_ = 0;
    }
    // A new step to apply now (its index), or -1. Starts the clock at the first call.
    int tick(uint64_t nowMs) {
        if (!on() || done_)
            return -1;
        if (!started_) {
            started_ = true;
            startMs_ = nowMs;
        }
        if (next_ < table_.size() && nowMs >= startMs_ + next_ * holdMs_)
            return static_cast<int>(next_++);
        return -1;
    }
    // True once, when the last step's hold is over: the launch's values come back.
    bool finished(uint64_t nowMs) {
        if (!on() || done_ || !started_ || next_ < table_.size() || nowMs < startMs_ + table_.size() * holdMs_)
            return false;
        done_ = true;
        return true;
    }
    bool done() const { return done_; }
    const std::vector<SizeSweepStep>& table() const { return table_; }

private:
    uint64_t holdMs_ = 0, startMs_ = 0;
    std::vector<SizeSweepStep> table_;
    size_t next_ = 0;
    bool started_ = false, done_ = false;
};

}  // namespace simqvfr
