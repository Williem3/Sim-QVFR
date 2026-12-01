// The eye tracker's samples checked before the focus box follows them (gaze.cpp): a tracker that stops updating, or
// sends far-off samples, while it still flags the gaze tracked.
//
// Measured 2026-11-30 (LMU, Pimax Dream Air, gaze trace): the gaze, eye-in-head, kept the very same value for 0.3-4.2 s
// at a time (12 times over a second in three minutes, most when looking up), every lookup flagged valid and tracked;
// the box sat where the tracker last had the eyes ("it hits a wall"). Twice a single sample 40-57 deg off came and then
// held ("the focus disappeared"). Before the session was FOCUSED the gaze was one constant value for 88 s.
//
// The gazefix1 run (2026-11-30) showed both checks as first written missing: the "same" value differed in its low bits
// (the VIEW lookup's head pose), so an exact compare never saw a freeze (31% of the time the gaze stayed within 0.01 deg
// for over 150 ms, 0 freezes found); and a glitch that held for a few samples confirmed itself on its second sample
// (8 of 8 far samples followed; 14 excursions over 15 deg, out and back within 0.7 s, followed for up to 35 frames).
//
// The gazefix2 run (2026-11-30, after a Pimax recalibration) showed what a freeze is on this tracker: it sends no new
// value while the eye holds still (p50 190-320 ms, often over a second, up to 4-5 s, at the edges and inside alike),
// the head still too (0.0-0.8 deg) at values the eyes plausibly held (a mirror, the screen's edge). Letting those go
// after a second sent the box to the centre on every long look, and a held far look never confirmed. The gazefix3 run
// showed the reading frozen through head turns both with the eyes on a spot in the cockpit (it froze 743 ms through a
// 5 deg turn, then caught up with the gaze back on the spot) and with the eyes riding along with the head (22 deg in
// 0.2 s): neither is a broken tracker, so a freeze never sends the box to the centre.
//
// Frozen: the gaze (eye-in-head) within `freezeTolDeg` of the value its run began with for `freezeMs` (measured against
// the run's first value, so a slow drift can't keep it live). Held (the caller keeps the last live gaze's spot in the
// game's space: a fixation through a head turn keeps its target). Follow: the head turned more than `freezeFollowDeg`
// (the gaze in the game's space moved that far) with the reading still frozen: the caller takes the frozen reading as
// it is, riding with the head.
// A jump: a sample more than `jumpDeg` from the last accepted gaze is a candidate; the last accepted gaze stands until
//  - `confirmMs` have passed with at least `confirmSamples` samples (repeats too: a held look) all within `confirmDeg`
//    of it: confirmed;
//  - or the samples keep moving away from the accepted gaze, `kMoveSamples` steps of `kMoveStepDeg` or more: confirmed
//    at once (an eye movement under way, sampled coarsely);
//  - a sample back within `confirmDeg` of the accepted gaze drops it (an out-and-back glitch);
//  - a sample far from both starts a new candidate.
// Pure: no OpenXR calls, any thread (one per filter).
#pragma once

#include <cmath>

namespace simqvfr {

struct GazeFilterSettings {
    double freezeMs = 150;      // 0: no freeze check
    double freezeTolDeg = 0.03;  // "the same value": within this of the run's first
    double freezeFollowDeg = 10;  // frozen through a head turn this large: follow the reading with the head; 0: never
    double jumpDeg = 15;        // 0: no jump check
    double confirmDeg = 8;
    double confirmMs = 100;
    int confirmSamples = 2;
};

// What the last feed decided about a jump, for the log and the trace.
struct GazeFilterEvent {
    enum Kind { None, Candidate, Confirmed, ConfirmedMove, Dropped, Replaced } kind = None;
    double deg = 0;        // the candidate's distance from the accepted gaze
    double pendingMs = 0;  // how long it had been pending
    int samples = 0;       // changed samples near it meanwhile
};

class GazeFilter {
public:
    enum class Verdict { Live, Frozen, Follow, Unconfirmed };

    static constexpr int kMoveSamples = 2;
    static constexpr double kMoveStepDeg = 1.0;

    // `dir` the gaze eye-in-head (unit vector, any frame that turns with the head), `nowMs` a steady clock; `world` the
    // same gaze in the game's space (it turns with the head while the eye-in-head value is frozen), null: unknown (a
    // freeze is then held, never followed).
    Verdict feed(const float (&dir)[3], double nowMs, const GazeFilterSettings& s, const float (*world)[3] = nullptr) {
        event_ = {};
        const bool changed = !have_ || degrees(dir, runStart_) > s.freezeTolDeg;
        if (changed) {
            copy(runStart_, dir);
            changedMs_ = nowMs;
            frozen_ = stuck_ = false;
            headTurnDeg_ = 0;
        }
        if (!have_) {
            have_ = true;
            copy(accepted_, dir);
            return Verdict::Live;
        }
        const bool frozen = s.freezeMs > 0 && nowMs - changedMs_ > s.freezeMs;
        if (frozen && world) {
            if (!frozen_)
                copy(frozenWorld_, *world);
            headTurnDeg_ = degrees(*world, frozenWorld_);
            if (s.freezeFollowDeg > 0 && headTurnDeg_ > s.freezeFollowDeg)
                stuck_ = true;
        }
        frozen_ = frozen;
        if (stuck_)
            return Verdict::Follow;
        if (frozen && !pending_)
            return Verdict::Frozen;
        if (s.jumpDeg <= 0) {
            pending_ = false;
            copy(accepted_, dir);
            return Verdict::Live;
        }
        const double fromAccepted = degrees(dir, accepted_);
        if (pending_) {
            const double pendingMs = nowMs - pendingSince_;
            if (fromAccepted <= s.confirmDeg) {  // back where the eyes were: a glitch, out and back
                set_event(GazeFilterEvent::Dropped, degrees(pendingDir_, accepted_), pendingMs);
                return accept(dir);
            }
            // Moving on away from the accepted gaze, a step at a time: an eye movement.
            const double lastFromAccepted = degrees(pendingLast_, accepted_);
            if (changed && fromAccepted >= lastFromAccepted + kMoveStepDeg && degrees(dir, pendingLast_) < s.jumpDeg) {
                copy(pendingLast_, dir);
                copy(pendingDir_, dir);
                if (++moveSteps_ >= kMoveSamples) {
                    set_event(GazeFilterEvent::ConfirmedMove, fromAccepted, pendingMs);
                    return accept(dir);
                }
                return Verdict::Unconfirmed;
            }
            if (degrees(dir, pendingDir_) <= s.confirmDeg) {  // settled near it (a repeat too: the tracker holds a look)
                copy(pendingLast_, dir);
                ++pendingSamples_;
                if (pendingMs >= s.confirmMs && pendingSamples_ >= s.confirmSamples) {
                    set_event(GazeFilterEvent::Confirmed, fromAccepted, pendingMs);
                    return accept(dir);
                }
                return Verdict::Unconfirmed;
            }
            if (!changed)
                return Verdict::Unconfirmed;
            if (fromAccepted > s.jumpDeg) {  // somewhere else again, far: a new candidate
                start_candidate(dir, nowMs);
                event_.kind = GazeFilterEvent::Replaced;
                event_.deg = fromAccepted;
                return Verdict::Unconfirmed;
            }
            // Between: nearer the accepted gaze than a jump, away from the candidate: the eyes moved on, follow.
            set_event(GazeFilterEvent::Dropped, degrees(pendingDir_, accepted_), pendingMs);
            return accept(dir);
        }
        if (fromAccepted > s.jumpDeg) {
            start_candidate(dir, nowMs);
            event_.kind = GazeFilterEvent::Candidate;
            event_.deg = fromAccepted;
            return Verdict::Unconfirmed;
        }
        return accept(dir);
    }

    // The last feed's jump decision (kind None: nothing to report).
    const GazeFilterEvent& event() const { return event_; }
    bool pending() const { return pending_; }
    // While frozen: how far the gaze in the game's space has turned since the freeze began (the head's turn).
    double head_turn_deg() const { return headTurnDeg_; }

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
    Verdict accept(const float (&dir)[3]) {
        pending_ = false;
        copy(accepted_, dir);
        return Verdict::Live;
    }
    void start_candidate(const float (&dir)[3], double nowMs) {
        pending_ = true;
        copy(pendingDir_, dir);
        copy(pendingLast_, dir);
        pendingSince_ = nowMs;
        pendingSamples_ = 0;
        moveSteps_ = 0;
    }
    void set_event(GazeFilterEvent::Kind kind, double deg, double pendingMs) {
        event_.kind = kind;
        event_.deg = deg;
        event_.pendingMs = pendingMs;
        event_.samples = pendingSamples_;
    }
    bool have_ = false, pending_ = false, frozen_ = false, stuck_ = false;
    float runStart_[3] = {}, accepted_[3] = {}, pendingDir_[3] = {}, pendingLast_[3] = {}, frozenWorld_[3] = {};
    double changedMs_ = 0, pendingSince_ = 0, headTurnDeg_ = 0;
    int pendingSamples_ = 0, moveSteps_ = 0;
    GazeFilterEvent event_;
};

}  // namespace simqvfr
