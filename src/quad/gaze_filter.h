// The eye tracker's samples checked before the focus box follows them (gaze.cpp): a tracker that stops updating, or
// sends one far-off sample, while it still flags the gaze tracked.
//
// Measured 2026-11-30 (LMU, Pimax Dream Air, gaze trace): the gaze, eye-in-head, kept the very same value for 0.3-4.2 s
// at a time (12 times over a second in three minutes, most when looking up), every lookup flagged valid and tracked;
// the box sat where the tracker last had the eyes ("it hits a wall"). Twice a single sample 40-57 deg off came and then
// held ("the focus disappeared"). Before the session was FOCUSED the gaze was one constant value for 88 s.
//
// Frozen: no new value (eye-in-head, exactly as the runtime gave it) for `freezeMs`: a live tracker's noise changes it
// every sample (the run's normal repeat: 4 ms). Unconfirmed: a sample more than `jumpDeg` from the last accepted one is
// taken only when the next new sample lands within `confirmDeg` of it (a real saccade that size is several samples
// long; a glitch is one); until then the last accepted gaze stands. Pure: no OpenXR calls, any thread (one per filter).
#pragma once

#include <cmath>

namespace simqvfr {

struct GazeFilterSettings {
    double freezeMs = 150;   // 0: no freeze check
    double jumpDeg = 30;     // 0: no jump check
    double confirmDeg = 8;
};

class GazeFilter {
public:
    enum class Verdict { Live, Frozen, Unconfirmed };

    // `dir` the gaze eye-in-head (unit vector, any frame that turns with the head), `nowMs` a steady clock.
    Verdict feed(const float (&dir)[3], double nowMs, const GazeFilterSettings& s) {
        const bool changed = !have_ || dir[0] != raw_[0] || dir[1] != raw_[1] || dir[2] != raw_[2];
        if (changed) {
            copy(raw_, dir);
            changedMs_ = nowMs;
        }
        if (!have_) {
            have_ = true;
            copy(accepted_, dir);
            return Verdict::Live;
        }
        if (s.freezeMs > 0 && nowMs - changedMs_ > s.freezeMs)
            return Verdict::Frozen;
        if (s.jumpDeg > 0 && degrees(dir, accepted_) > s.jumpDeg) {
            // The second new sample near the first far one: a real move.
            if (pending_ && changed && degrees(dir, pendingDir_) <= s.confirmDeg) {
                pending_ = false;
                copy(accepted_, dir);
                return Verdict::Live;
            }
            if (changed) {
                pending_ = true;
                copy(pendingDir_, dir);
            }
            return Verdict::Unconfirmed;
        }
        pending_ = false;
        copy(accepted_, dir);
        return Verdict::Live;
    }

    void reset() { *this = GazeFilter{}; }

    static double degrees(const float (&a)[3], const float (&b)[3]) {
        const double c = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        return std::acos(c > 1 ? 1 : c < -1 ? -1 : c) * 57.29577951308232;
    }

private:
    static void copy(float (&to)[3], const float (&from)[3]) {
        to[0] = from[0];
        to[1] = from[1];
        to[2] = from[2];
    }
    bool have_ = false, pending_ = false;
    float raw_[3] = {}, accepted_[3] = {}, pendingDir_[3] = {};
    double changedMs_ = 0;
};

}  // namespace simqvfr
