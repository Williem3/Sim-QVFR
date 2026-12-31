// When the layer calls xrSyncActions for the gaze (layer/gaze_sync.cpp), while the game syncs none itself.
//
// Some runtimes read the gaze at xrLocateSpace, others give the one of the last xrSyncActions. On the first kind (Pimax
// OpenXR) a sync before each lookup is runtime time for nothing; on the second (SteamVR) the gaze only moves with it.
// Which kind runs is found out: the gaze is looked up for the same time right before and right after a sync,
// eye-in-head. While the eyes move, a gaze of the second kind jumps there each time.
//
// Judged by eye movements, not by samples:
//  - The lookups come faster than the tracker's samples, so on a runtime of the first kind a new sample often lands
//    between the two lookups of a moving eye. All comparisons of one movement (kMovementMs from its first step) are
//    therefore summed up: it counts as a jump when at least half of the way was made at the syncs.
//  - A gaze kept in the room looks like one of the first kind while the head turns and the eyes hold a point: many
//    samples of one turn must not add up. Movements are kSeparateMs apart, and a step slower than kStepDegPerMs starts none.
//
// Until the verdict, and with a gaze of the second kind or no clear answer: a sync before every lookup. With the first
// kind one every kEveryMs, each of them a check: jumps at kBackAt / 2 in a row bring the syncs before every lookup back.
//
// Times in ms on a steady clock. Pure: no OpenXR calls and no lock (the layer calls it under its own).
#pragma once

#include <algorithm>
#include <cmath>

namespace simqvfr {

struct GazeLook {
    bool ok = false;             // tracked, `dir` is valid
    double dir[3] = {0, 0, -1};  // unit vector, eye-in-head
};

inline double degrees_between(const GazeLook& a, const GazeLook& b) {
    const double x = a.dir[0] - b.dir[0], y = a.dir[1] - b.dir[1], z = a.dir[2] - b.dir[2];
    return 2 * std::asin(std::min(std::sqrt(x * x + y * y + z * z) / 2, 1.0)) * 57.29577951308232;
}

class GazeSync {
  public:
    enum class Mode { Testing, EveryLookup, OnDemand };  // Testing syncs before every lookup too
    enum class Change { None, Fresh, Latched, Unclear, Back };

    static constexpr double kEveryMs = 1000;          // OnDemand: at least this often
    static constexpr double kUntrackedEveryMs = 100;  // OnDemand: while the gaze is not tracked (an inactive action)
    static constexpr double kSuspectEveryMs = 300;    // OnDemand: after a jump, until it is settled

    static constexpr double kStepDeg = 0.5;        // between two syncs: the eyes move (over the tracker's scatter)
    static constexpr double kStepDegPerMs = 0.1;   // ... at least this fast (held on a point in a head turn: slower)
    static constexpr double kMovementMs = 80;      // one movement: the comparisons within this of its first step
    static constexpr double kMovementDeg = 2;      // ... and counted from this way on
    static constexpr double kSeparateMs = 300;     // from one movement's start to the next one's
    static constexpr int kMovements = 20;          // the verdict's least
    static constexpr int kFreshJumpsIn = 10;       // Fresh: at most one jump in this many movements
    static constexpr int kUnclearMovements = 200;  // no verdict by then, or in kTestMs of tracked gaze: Unclear
    static constexpr double kTestMs = 240'000;
    static constexpr double kTestGapMs = 50;  // a longer gap between two syncs counts as this much of kTestMs

    static constexpr double kMovedDeg = 1;  // OnDemand: the eyes moved since the last sync
    static constexpr int kBackAt = 6;       // OnDemand: a jump counts 2 up, a movement without one 1 down

    Mode mode() const { return mode_; }
    int movements() const { return movements_; }
    int jumps() const { return jumps_; }
    double last_jump_deg() const { return lastJumpDeg_; }

    // The session's state or the active sets changed: due at once.
    void changed() { changed_ = true; }

    bool due(double now) const {
        if (mode_ != Mode::OnDemand || changed_ || lastMs_ < 0) return true;
        return now - lastMs_ >= (!tracked_ ? kUntrackedEveryMs : against_ > 0 ? kSuspectEveryMs : kEveryMs);
    }
    // For a sync at `now`: the gaze is also looked up before it. OnDemand not at every sync, as others than the due ones
    // may come close together (the settings menu's), where a new sample between the lookups weighs too much.
    bool compares(double now) const {
        if (mode_ == Mode::EveryLookup || changed_ || !last_.ok) return false;
        return mode_ == Mode::Testing || now - comparedMs_ >= (against_ > 0 ? kSuspectEveryMs : kEveryMs / 2);
    }

    // A lookup without a sync: whether the gaze was tracked.
    void looked_up(bool tracked) { tracked_ = tracked; }

    // A sync with no lookup around it: the game's, or the settings menu's.
    void synced_elsewhere(double now) {
        lastMs_ = now;
        changed_ = false;
        last_ = GazeLook{};
    }

    // The layer's sync before a lookup, `after`; `before` null: not looked up before the sync.
    Change synced(double now, const GazeLook* before, const GazeLook& after) {
        Change change = Change::None;
        if (before && last_.ok && after.ok) {
            const double moved = degrees_between(after, last_);
            const double jump = before->ok ? degrees_between(*before, after) : moved;
            change = mode_ == Mode::Testing ? test(now, moved, jump) : check(moved, jump);
            comparedMs_ = now;
        }
        lastMs_ = now;
        changed_ = false;
        tracked_ = after.ok;
        last_ = after;
        return change;
    }

  private:
    Mode mode_ = Mode::Testing;
    bool changed_ = false, tracked_ = false;
    double lastMs_ = -1, comparedMs_ = -1e9;
    GazeLook last_;  // right after the last sync
    double lastJumpDeg_ = 0;
    // Testing: the movement being summed up, those counted, and the time compared so far.
    bool moving_ = false;
    double movementMs_ = -1e9, movedDeg_ = 0, jumpedDeg_ = 0, testedMs_ = 0;
    int movements_ = 0, jumps_ = 0;
    int against_ = 0;  // OnDemand (kBackAt)

    Change test(double now, double moved, double jump) {
        const double gapMs = now - lastMs_;
        testedMs_ += std::min(gapMs, kTestGapMs);
        Change change = Change::None;
        if (moving_ && now - movementMs_ > kMovementMs) change = movement_ended();
        if (mode_ == Mode::Testing && moved >= std::max(kStepDeg, kStepDegPerMs * gapMs)) {
            if (!moving_ && now - movementMs_ >= kSeparateMs) {
                moving_ = true;
                movementMs_ = now;
                movedDeg_ = jumpedDeg_ = 0;
            }
            if (moving_) {
                movedDeg_ += moved;
                jumpedDeg_ += jump;
            }
        }
        if (mode_ == Mode::Testing && testedMs_ >= kTestMs) {
            mode_ = Mode::EveryLookup;
            change = Change::Unclear;
        }
        return change;
    }

    Change movement_ended() {
        moving_ = false;
        if (movedDeg_ < kMovementDeg) {
            movementMs_ = -1e9;  // none after all: the next may start at once
            return Change::None;
        }
        ++movements_;
        if (jumpedDeg_ * 2 >= movedDeg_) {
            ++jumps_;
            lastJumpDeg_ = jumpedDeg_;
        }
        if (movements_ < kMovements) return Change::None;
        if (jumps_ * kFreshJumpsIn <= movements_) {
            mode_ = Mode::OnDemand;
            return Change::Fresh;
        }
        if (jumps_ * 2 < movements_ && movements_ < kUnclearMovements) return Change::None;
        mode_ = Mode::EveryLookup;
        return jumps_ * 2 >= movements_ ? Change::Latched : Change::Unclear;
    }

    Change check(double moved, double jump) {
        if (moved < kMovedDeg) return Change::None;
        // A gaze kept in the room can come part of the way with the head: a quarter is enough here.
        const bool jumped = jump * 4 > moved;
        if (jumped) lastJumpDeg_ = jump;
        against_ = jumped ? against_ + 2 : std::max(against_ - 1, 0);
        if (against_ < kBackAt) return Change::None;
        mode_ = Mode::EveryLookup;
        return Change::Back;
    }
};

}  // namespace simqvfr
