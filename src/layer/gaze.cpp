// Where the eyes look: the gaze direction, the gaze thread, the steady gaze and their reports.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <string>
#include <thread>

#include "log.h"
#include "quad/gaze_filter.h"
#include "quad/gaze_steady.h"
#include "xr.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

constexpr XrDuration kGazeHoldNs = 500'000'000;  // keep the last gaze this long, then recentre

// A frozen gaze (quad/gaze_filter.h) is held for as long as it lasts (the Pimax sends no new value while the eye holds
// still): the last live gaze's spot in the game's space; past gaze_freeze_follow_deg of head turn the frozen reading is
// taken as live (it rides with the head). Never a glide to the centre: only an untracked gaze does that (kGazeHoldNs).
constexpr XrDuration kFrozenHoldNs = std::numeric_limits<XrDuration>::max();
XrDuration held_for(bool frozen) { return frozen ? kFrozenHoldNs : kGazeHoldNs; }
bool live_verdict(GazeFilter::Verdict v) { return v == GazeFilter::Verdict::Live || v == GazeFilter::Verdict::Follow; }

GazeNowInfo lastGazeNow;  // render thread (gaze_now)

// VIEW spaces of the layer's own: the gaze eye-in-head, as the tracker has it, for the filter (quad/gaze_filter.h) and
// the gaze trace. The gaze thread's, and the direct lookup's (under gaze.mutex); both go at the session's end.
XrSpace threadView = XR_NULL_HANDLE, directView = XR_NULL_HANDLE;

// The gaze filter, one per path (the thread's on the thread, the direct one under gaze.mutex), and what it found, for
// the log. Each decision is logged (kFilterLogLines in all, then counted) and goes to the gaze trace's E rows.
struct FilterState {
    GazeFilter filter;
    bool frozen = false, stuck = false;
    double frozenSinceMs = 0;
};
FilterState threadFilter, directFilter;
constexpr int kFilterLogLines = 60;
std::atomic<int> filterLogLines{0};
std::atomic<uint64_t> freezes{0}, freezesStuck{0}, candidates{0}, confirmed{0}, confirmedMoves{0}, dropped{0},
    replaced{0};
std::atomic<double> frozenMs{0}, longestFreezeMs{0};

double steady_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

GazeFilterSettings filter_settings() {
    GazeFilterSettings s;
    s.freezeMs = experiment.gazeFreezeMs;
    s.freezeTolDeg = experiment.gazeFreezeTolDeg;
    s.freezeFollowDeg = experiment.gazeFreezeFollowDeg;
    s.jumpDeg = experiment.gazeJumpDeg;
    s.confirmMs = experiment.gazeConfirmMs;
    return s;
}

bool filter_on() { return experiment.gazeFreezeMs > 0 || experiment.gazeJumpDeg > 0; }

// A VIEW space of the layer's own in `view`, made once. False: none (the runtime refused it).
bool ensure_view(XrSession session, XrSpace& view) {
    if (!view && next.CreateReferenceSpace) {
        XrReferenceSpaceCreateInfo viewInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        viewInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        viewInfo.poseInReferenceSpace.orientation.w = 1;
        if (XR_FAILED(next.CreateReferenceSpace(session, &viewInfo, &view)))
            view = XR_NULL_HANDLE;
    }
    return view != XR_NULL_HANDLE;
}

// The space of the layer's gaze action, made once. False: none (the runtime refused it). Under gaze.mutex.
bool ensure_gaze_space(XrSession session) {
    if (!gaze.space) {
        XrActionSpaceCreateInfo spaceInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        spaceInfo.action = gaze.action;
        spaceInfo.poseInActionSpace.orientation.w = 1;
        if (XR_FAILED(next.CreateActionSpace(session, &spaceInfo, &gaze.space))) gaze.space = XR_NULL_HANDLE;
    }
    return gaze.space != XR_NULL_HANDLE;
}

// One of the filter's decisions: the log (the first kFilterLogLines) and the trace's E row `what`.
void filter_note(const char* what, const char* line) {
    if (filterLogLines.fetch_add(1) < kFilterLogLines)
        logf("gaze: %s", line);
    if (experiment.gazeTrace)
        gaze_trace_note(what, line);
}

// A tracked sample through the filter: eye-in-head when the VIEW lookup gave it, else as located in the game's space
// (a freeze shows there too while the head is still; never followed then). Logs and traces each decision: a freeze
// found (FROZEN_HOLD), followed with the head (FROZEN_FOLLOW) and ended; a jump's candidate, confirmed (by time or as a
// movement), dropped, replaced.
GazeFilter::Verdict filter_sample(FilterState& f, bool haveHead, const XrVector3f& head, const XrVector3f& located) {
    const XrVector3f& d = haveHead ? head : located;
    const float dir[3] = {d.x, d.y, d.z};
    const float world[3] = {located.x, located.y, located.z};
    const double now = steady_ms();
    const GazeFilter::Verdict v = f.filter.feed(dir, now, filter_settings(), haveHead ? &world : nullptr);
    const double yaw = std::atan2(d.x, -d.z) * 57.29577951308232;
    const double pitch = std::atan2(d.y, std::sqrt(d.x * d.x + d.z * d.z)) * 57.29577951308232;
    char line[240];
    const bool frozenNow = v == GazeFilter::Verdict::Frozen || v == GazeFilter::Verdict::Follow ||
                           (f.frozen && v == GazeFilter::Verdict::Unconfirmed && f.filter.pending());
    if ((v == GazeFilter::Verdict::Frozen || v == GazeFilter::Verdict::Follow) && !f.frozen) {
        f.frozen = true;
        f.stuck = false;
        f.frozenSinceMs = now - experiment.gazeFreezeMs;  // the value stopped changing then
        ++freezes;
        std::snprintf(line, sizeof(line), "the tracker's gaze froze at %.1f right %.1f up%s (within %.2f deg for %d ms, "
                      "still flagged tracked): the box holds that spot in the cockpit", yaw, pitch,
                      haveHead ? " (eye-in-head)" : "", experiment.gazeFreezeTolDeg.load(), experiment.gazeFreezeMs.load());
        filter_note("FROZEN_HOLD", line);
    } else if (f.frozen && !frozenNow) {
        f.frozen = false;
        const bool wasStuck = f.stuck;
        f.stuck = false;
        const double ms = now - f.frozenSinceMs;
        frozenMs = frozenMs.load() + ms;
        if (ms > longestFreezeMs.load())
            longestFreezeMs = ms;
        std::snprintf(line, sizeof(line), "the tracker's gaze live again after %.0f ms frozen%s, at %.1f right %.1f up",
                      ms, wasStuck ? " (the box had followed the reading with the head)" : "", yaw, pitch);
        filter_note("UNFROZEN", line);
    }
    if (v == GazeFilter::Verdict::Follow && f.frozen && !f.stuck) {
        f.stuck = true;
        ++freezesStuck;
        std::snprintf(line, sizeof(line), "the tracker's gaze frozen %.0f ms while the head turned %.1f deg (over "
                      "gaze_freeze_follow_deg %.1f): the box follows the frozen reading, riding with the head",
                      now - f.frozenSinceMs, f.filter.head_turn_deg(), experiment.gazeFreezeFollowDeg.load());
        filter_note("FROZEN_FOLLOW", line);
    }
    const GazeFilterEvent& e = f.filter.event();
    switch (e.kind) {
    case GazeFilterEvent::Candidate:
        ++candidates;
        std::snprintf(line, sizeof(line), "a sample %.1f right %.1f up, %.0f deg from the accepted gaze (over %.0f): a "
                      "candidate, the box stays until it holds %d ms there", yaw, pitch, e.deg,
                      experiment.gazeJumpDeg.load(), experiment.gazeConfirmMs.load());
        filter_note("JUMP_HELD", line);
        break;
    case GazeFilterEvent::Confirmed:
        ++confirmed;
        std::snprintf(line, sizeof(line), "the candidate confirmed at %.1f right %.1f up (%.0f deg) after %.0f ms, %d "
                      "live samples there: the box follows", yaw, pitch, e.deg, e.pendingMs, e.samples);
        filter_note("JUMP_CONFIRMED", line);
        break;
    case GazeFilterEvent::ConfirmedMove:
        ++confirmedMoves;
        std::snprintf(line, sizeof(line), "the candidate confirmed as an eye movement (samples moving on, %.0f deg) after "
                      "%.0f ms, at %.1f right %.1f up: the box follows", e.deg, e.pendingMs, yaw, pitch);
        filter_note("JUMP_MOVE", line);
        break;
    case GazeFilterEvent::Dropped:
        ++dropped;
        std::snprintf(line, sizeof(line), "the candidate (%.0f deg away) dropped after %.0f ms, %d live samples there: "
                      "the gaze back at %.1f right %.1f up", e.deg, e.pendingMs, e.samples, yaw, pitch);
        filter_note("JUMP_DROPPED", line);
        break;
    case GazeFilterEvent::Replaced:
        ++replaced;
        std::snprintf(line, sizeof(line), "a new candidate at %.1f right %.1f up (%.0f deg), far from the last one",
                      yaw, pitch, e.deg);
        filter_note("JUMP_REPLACED", line);
        break;
    default:
        break;
    }
    return v;
}

}  // namespace

const GazeNowInfo& gaze_now_info() { return lastGazeNow; }

// Gaze direction in `base` at `time`; false while gaze is not tracked (then the last tracked
// direction is used for a short while, then straight ahead).
bool gaze_direction(XrSession session, XrSpace base, XrTime time, XrVector3f& direction) {
    XrSpace space = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    {
        std::lock_guard guard(gaze.mutex);
        if (!gaze.attached || !ensure_gaze_space(session)) return false;
        space = gaze.space;
        ensure_view(session, directView);
        view = directView;
    }
    const LookupSync sync = sync_before_lookup(session, space, view, time, SyncBy::GameThread);
    std::lock_guard guard(gaze.mutex);
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    ++gaze.queries;
    if (experiment.gaze)
        ++gaze.wantedQueries;
    const XrResult located = next.LocateSpace(space, base, time, &location);
    const bool ok = XR_SUCCEEDED(located) && (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                    (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT);
    if (experiment.gazeTrace)
        gaze_trace_lookup('D', base, time, located, location.locationFlags, location.pose.orientation, 0);
    GazeFilter::Verdict verdict = GazeFilter::Verdict::Live;
    XrVector3f head{0, 0, -1};
    bool haveHead = false;
    if (ok && (filter_on() || experiment.gazeTrace || sync.wantsHead)) {
        if (view) {
            XrSpaceLocation inView{XR_TYPE_SPACE_LOCATION};
            const XrResult rv = next.LocateSpace(space, view, time, &inView);
            haveHead = XR_SUCCEEDED(rv) && (inView.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
            head = rotate(inView.pose.orientation, {0, 0, -1});
            if (experiment.gazeTrace)
                gaze_trace_view(time, rv, inView.locationFlags, inView.pose.orientation);
        }
        if (filter_on())
            verdict = filter_sample(directFilter, haveHead, head, rotate(location.pose.orientation, {0, 0, -1}));
    }
    sync_after_lookup(sync, ok, haveHead ? &head : nullptr);
    const bool liveSample = ok && live_verdict(verdict);
    if (ok)
        ++gaze.tracked;
    if (liveSample) {
        gaze.direction = rotate(location.pose.orientation, {0, 0, -1});
        gaze.directionTime = time;
        if (!gaze.firstLogged)
            logf("gaze: first tracked sample, direction %.3f,%.3f,%.3f", gaze.direction.x, gaze.direction.y,
                 gaze.direction.z);
        gaze.firstLogged = true;
        runtime_info(L"eye_tracking", L"1");
    }
    const XrDuration hold = held_for(directFilter.frozen && !directFilter.stuck);
    if (!liveSample && (gaze.directionTime == 0 || time - gaze.directionTime > hold))
        return false;
    direction = gaze.direction;
    return true;
}

namespace {

// While the layer's own gaze action has never tracked: after kGazeUntrackedLookups lookups, logs why (the lookup's
// result and flags, whether each gaze action is active), and moves the lookups to a space of the game's own gaze
// action if it bound one (X-Plane: the layer's action stayed untracked while the game's set and its binding were in
// place). From the gaze thread.
constexpr uint64_t kGazeUntrackedLookups = 500;

void gaze_untracked_check(XrSession session, bool ok, XrResult located, XrSpaceLocationFlags flags) {
    std::lock_guard guard(gaze.mutex);
    // Early (the session often not yet FOCUSED then: actions inactive by the spec) and again that many lookups after
    // it first became FOCUSED, the check that tells a runtime holding focus back from one sending no gaze.
    const bool early = gaze.queries + 1 == kGazeUntrackedLookups;
    const bool afterFocus = gaze.everFocused && gaze.queries + 1 == gaze.focusedQueries + kGazeUntrackedLookups;
    if (ok || gaze.tracked > 0 || (!early && !afterFocus))
        return;
    const auto active = [&](XrAction action) {
        if (!action || !next.GetActionStatePose)
            return std::string("none");
        XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
        info.action = action;
        XrActionStatePose state{XR_TYPE_ACTION_STATE_POSE};
        const XrResult r = next.GetActionStatePose(session, &info, &state);
        return XR_SUCCEEDED(r) ? std::string(state.isActive ? "active" : "inactive") : "error " + std::to_string(r);
    };
    std::string eyesProfile = "?";
    XrPath eyes = XR_NULL_PATH;
    if (next.GetCurrentInteractionProfile && XR_SUCCEEDED(next.StringToPath(gaze.instance, "/user/eyes_ext", &eyes))) {
        XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
        const XrResult r = next.GetCurrentInteractionProfile(session, eyes, &state);
        eyesProfile = XR_FAILED(r) ? "error " + std::to_string(r)
                      : state.interactionProfile == XR_NULL_PATH ? std::string("none")
                                                                 : path_name(gaze.instance, state.interactionProfile);
    }
    const char* const sessionState = gaze.sessionState == XR_SESSION_STATE_FOCUSED   ? "FOCUSED"
                                     : gaze.sessionState == XR_SESSION_STATE_VISIBLE ? "VISIBLE, not focused"
                                     : gaze.everFocused                              ? "not focused now"
                                                                                     : "not yet focused";
    logf(
        "gaze: no tracked sample in %llu lookups%s (xrLocateSpace %d, flags 0x%llx; the layer's gaze action %s, the "
        "game's %s; %llu game syncs, %llu by the layer since; /user/eyes_ext profile %s; session %s)",
        static_cast<unsigned long long>(kGazeUntrackedLookups), afterFocus && !early ? " since FOCUSED" : "", located,
        static_cast<unsigned long long>(flags), active(gaze.action).c_str(), active(gaze.gameAction).c_str(),
        static_cast<unsigned long long>(gaze.appSyncs), static_cast<unsigned long long>(gaze.layerSyncs),
        eyesProfile.c_str(), sessionState);
    if (gaze.gameAction && !gaze.gameSpace) {
        XrActionSpaceCreateInfo spaceInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        spaceInfo.action = gaze.gameAction;
        spaceInfo.poseInActionSpace.orientation.w = 1;
        const XrResult r = next.CreateActionSpace(session, &spaceInfo, &gaze.gameSpace);
        if (XR_FAILED(r))
            gaze.gameSpace = XR_NULL_HANDLE;
        logf("gaze: lookups moved to the game's own gaze action: %d", r);
    }
}

void gaze_thread_run() {
    std::unique_lock lock(gazeThread.mutex);
    const auto period = std::chrono::microseconds(1'000'000 / std::max(1, experiment.gazePollHz));
    while (!gazeThread.stop) {
        const auto due = std::chrono::steady_clock::now() + period;
        lock.unlock();
        // From reading `base` to the end of the lookup: the game's xrDestroySpace waits here and clears it first.
        std::unique_lock locating(gazeThread.locateMutex);
        XrSession session;
        XrSpace base;
        XrTime time;
        {
            std::lock_guard guard(gazeThread.mutex);
            session = gazeThread.session;
            base = gazeThread.base;
            time = gazeThread.time;
        }
        XrSpace space = XR_NULL_HANDLE;
        {
            std::lock_guard guard(gaze.mutex);
            if (gaze.attached) {
                ensure_gaze_space(session);
                space = gaze.gameSpace ? gaze.gameSpace : gaze.space;
            }
        }
        // While the game syncs nothing: synced here, off the game's threads, when the gaze or the menu needs it.
        LookupSync sync;
        if (session) {
            ensure_view(session, threadView);
            sync = sync_before_lookup(session, space, threadView, base ? time : 0, SyncBy::GazeThread);
        }
        if (space && base && time) {
            XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
            const auto t0 = std::chrono::steady_clock::now();
            const XrResult located = next.LocateSpace(space, base, time, &location);
            const double lookupMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (experiment.gazeTrace)
                gaze_trace_lookup('T', base, time, located, location.locationFlags, location.pose.orientation, lookupMs);
            // The same gaze against VIEW: what the tracker says, eye-in-head, whatever space the game uses (the filter's
            // input, and the trace's).
            XrVector3f head{0, 0, -1};
            bool haveHead = false;
            if ((filter_on() || experiment.gazeTrace || sync.wantsHead) && ensure_view(session, threadView)) {
                XrSpaceLocation inView{XR_TYPE_SPACE_LOCATION};
                const XrResult rv = next.LocateSpace(space, threadView, time, &inView);
                haveHead = XR_SUCCEEDED(rv) && (inView.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
                head = rotate(inView.pose.orientation, {0, 0, -1});
                if (experiment.gazeTrace)
                    gaze_trace_view(time, rv, inView.locationFlags, inView.pose.orientation);
            }
            locating.unlock();
            const bool ok = XR_SUCCEEDED(located) &&
                            (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                            (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT);
            const double ms = lookupMs;
            gaze_untracked_check(session, ok, located, location.locationFlags);
            const XrVector3f direction = rotate(location.pose.orientation, {0, 0, -1});
            const GazeFilter::Verdict verdict = ok && filter_on() ? filter_sample(threadFilter, haveHead, head, direction)
                                                                  : GazeFilter::Verdict::Live;
            const bool liveSample = ok && live_verdict(verdict);
            bool first = false;
            {
                std::lock_guard guard(gaze.mutex);  // the counts the overlay and the log read
                sync_after_lookup(sync, ok, haveHead ? &head : nullptr);
                ++gaze.queries;
                if (experiment.gaze)
                    ++gaze.wantedQueries;
                if (ok) {
                    ++gaze.tracked;
                    first = !gaze.firstLogged;
                    gaze.firstLogged = true;
                }
                if (liveSample) {
                    gaze.direction = direction;
                    gaze.directionTime = time;
                }
            }
            if (first) {
                logf("gaze: first tracked sample (gaze thread, %d Hz), direction %.3f,%.3f,%.3f", experiment.gazePollHz,
                     direction.x, direction.y, direction.z);
                runtime_info(L"eye_tracking", L"1");
            }
            lock.lock();
            gazeThread.frozen = ok && threadFilter.frozen;
            gazeThread.stuck = ok && threadFilter.stuck;
            if (liveSample && gazeThread.base) {  // not if the space went meanwhile (layerDestroySpace cleared it)
                gazeThread.direction = direction;
                gazeThread.directionTime = time;
                gazeThread.directionBase = base;
            }
            ++gazeThread.lookups;
            gazeThread.lookupMs += ms;
            gazeThread.lookupMaxMs = std::max(gazeThread.lookupMaxMs, ms);
        } else {
            locating.unlock();
            if (sync.synced) {
                std::lock_guard guard(gaze.mutex);
                sync_after_lookup(sync, false, nullptr);
            }
            lock.lock();
        }
        gazeThread.wake.wait_until(lock, due, [] { return gazeThread.stop; });
    }
}

}  // namespace

void gaze_thread_stop() {
    std::thread thread;
    {
        std::lock_guard guard(gazeThread.mutex);
        gazeThread.stop = true;
        thread.swap(gazeThread.thread);
    }
    gazeThread.wake.notify_all();
    if (thread.joinable())
        thread.join();
    {
        std::lock_guard guard(gaze.mutex);
        for (XrSpace* view : {&threadView, &directView})  // the layer's VIEW spaces, the thread gone
            if (*view && next.DestroySpace) {
                next.DestroySpace(*view);
                *view = XR_NULL_HANDLE;
            }
        threadFilter = FilterState{};
        directFilter = FilterState{};
    }
    std::lock_guard guard(gazeThread.mutex);  // ready for the next session
    gazeThread.stop = false;
    gazeThread.session = XR_NULL_HANDLE;
    gazeThread.base = XR_NULL_HANDLE;
    gazeThread.time = gazeThread.directionTime = 0;
    gazeThread.direction = {0, 0, -1};
    gazeThread.directionBase = XR_NULL_HANDLE;
    gazeThread.frozen = gazeThread.stuck = false;
    gazeThread.lookups = 0;
    gazeThread.lookupMs = gazeThread.lookupMaxMs = 0;
}

// The gaze for ACE's xrLocateViews in views4: from the gaze thread while it can run (it is started on the first call),
// else looked up here. False while not tracked (the last tracked gaze is kept kGazeHoldNs).
bool gaze_now(XrSession session, XrSpace base, XrTime time, XrVector3f& direction) {
    bool threaded = experiment.gazeThread;
    bool syncsOwn = false;
    if (threaded) {
        std::lock_guard guard(gaze.mutex);
        // The game syncs its actions (and ours with them), or nobody does and the thread syncs ours itself (attached
        // alone, or OpenComposite only looks for controllers).
        syncsOwn = (gaze.syncsOwn || gaze.querySyncs > 0) && gaze.appSyncs == 0;
        threaded = gaze.attached && (gaze.appSyncs > 0 || syncsOwn);
    }
    if (!threaded) {
        const bool ok = gaze_direction(session, base, time, direction);
        lastGazeNow = {'D', ok, base, ok ? time : 0, direction};
        if (ok) {
            std::lock_guard guard(gaze.mutex);
            lastGazeNow.resultTime = gaze.directionTime;
        }
        return ok;
    }
    std::lock_guard guard(gazeThread.mutex);
    gazeThread.session = session;
    gazeThread.base = base;
    gazeThread.time = time;
    if (!gazeThread.thread.joinable() && !gazeThread.stop) {
        gazeThread.thread = std::thread(gaze_thread_run);
        logf("gaze: looked up on the layer's own thread at %d Hz (gaze_thread)%s", experiment.gazePollHz,
             syncsOwn ? ", which syncs the layer's action set itself (the game syncs none)" : "");
    }
    lastGazeNow = {'T', false, gazeThread.directionBase, gazeThread.directionTime, gazeThread.direction};
    const XrDuration hold = held_for(gazeThread.frozen && !gazeThread.stuck);
    if (gazeThread.directionTime == 0 || time - gazeThread.directionTime > hold)
        return false;
    direction = gazeThread.direction;
    lastGazeNow.ok = true;
    return true;
}

namespace {
SteadyGaze steady;      // render thread (pick_gaze)
std::mutex zoneMutex;   // gazeHold's zone counts: pick_gaze's thread against the report's
}  // namespace

// `direction` (unit, from gaze_now or gaze_direction) replaced by the held gaze (quad/gaze_steady.h: the zone widens with
// the tracker's scatter, up to [quad] gaze_deadzone_max_deg); `tracked` false drops the hold. Render thread.
double steady_gaze(bool tracked, XrVector3f& direction, const XrQuaternionf& head) {
    if (!tracked) {
        gazeHold.held = false;
        steady.reset();
        return 0;
    }
    const SteadyGaze::Result r =
        steady.update(direction, experiment.gazeDeadzone.load(std::memory_order_relaxed),
                      experiment.gazeDeadzoneMaxDeg.load(std::memory_order_relaxed));
    ++gazeHold.samples;
    if (r.moved)
        ++gazeHold.moves;
    gazeHold.direction = r.direction;
    gazeHold.held = true;
    // The zone by region of the gaze against the head (left/centre/right x up/middle/down, 20 deg out).
    const XrVector3f h = rotate_by(qconj(head), r.direction);
    const double yaw = std::atan2(h.x, -h.z) * 57.29577951308232;
    const double pitch = std::atan2(h.y, std::sqrt(h.x * h.x + h.z * h.z)) * 57.29577951308232;
    const int region = (yaw < -20 ? 0 : yaw > 20 ? 2 : 1) + 3 * (pitch > 20 ? 0 : pitch < -20 ? 2 : 1);
    std::lock_guard guard(zoneMutex);
    gazeHold.zoneSum[region] += r.zoneDeg;
    gazeHold.zoneMax[region] = std::max(gazeHold.zoneMax[region], r.zoneDeg);
    ++gazeHold.zoneFrames[region];
    gazeHold.zoneWide[region] += r.zoneDeg > experiment.gazeDeadzone + 0.05 ? 1 : 0;
    direction = r.direction;
    return r.zoneDeg;
}

// For the log, every report: how often the held gaze moved, of the tracked frames since the last one, and the zone's
// width by region (render thread's counts, read here between reports).
void gaze_hold_report() {
    const uint64_t samples = gazeHold.samples.exchange(0), moves = gazeHold.moves.exchange(0);
    if (!samples)
        return;
    static const char* const names[9] = {"up-left",   "up",   "up-right",   "left",     "centre",
                                         "right",     "down-left", "down", "down-right"};
    std::string zones;
    std::lock_guard guard(zoneMutex);
    for (int i = 0; i < 9; ++i) {
        if (!gazeHold.zoneFrames[i])
            continue;
        char part[96];
        std::snprintf(part, sizeof(part), "%s%s %.1f avg %.1f max (%.0f%% widened, %llu frames)", zones.empty() ? "" : ", ",
                      names[i], gazeHold.zoneSum[i] / gazeHold.zoneFrames[i], gazeHold.zoneMax[i],
                      100.0 * gazeHold.zoneWide[i] / gazeHold.zoneFrames[i],
                      static_cast<unsigned long long>(gazeHold.zoneFrames[i]));
        zones += part;
        gazeHold.zoneSum[i] = gazeHold.zoneMax[i] = 0;
        gazeHold.zoneFrames[i] = gazeHold.zoneWide[i] = 0;
    }
    logf("gaze dead-zone %.1f deg (up to %.1f with the tracker's scatter): the focus box moved on %llu of %llu tracked "
         "frames (%.0f%%); the zone by region, deg: %s",
         experiment.gazeDeadzone.load(), experiment.gazeDeadzoneMaxDeg.load(), moves, samples, 100.0 * moves / samples,
         zones.c_str());
}

// For the log, every report: the gaze thread's lookups since the last one.
void gaze_thread_report(double seconds) {
    gaze_sync_report(seconds);
    using ull = unsigned long long;
    const ull f = freezes.exchange(0), fl = freezesStuck.exchange(0), c = candidates.exchange(0),
              cc = confirmed.exchange(0), cm = confirmedMoves.exchange(0), dr = dropped.exchange(0),
              rp = replaced.exchange(0);
    if (f || c || fl)
        logf("gaze filter: %llu freezes of the tracker (%.0f ms frozen in all, longest %.0f ms; %llu frozen through a "
             "head turn over %.1f deg, so followed with the head); %llu jump candidates: %llu confirmed by time, %llu as an eye "
             "movement, %llu dropped (back), %llu replaced (gaze_freeze_ms %d, gaze_freeze_tol_deg %.2f, gaze_jump_deg "
             "%.0f, gaze_confirm_ms %d)",
             f, frozenMs.exchange(0), longestFreezeMs.exchange(0), fl, experiment.gazeFreezeFollowDeg.load(), c, cc, cm, dr,
             rp, experiment.gazeFreezeMs.load(), experiment.gazeFreezeTolDeg.load(), experiment.gazeJumpDeg.load(),
             experiment.gazeConfirmMs.load());
    std::lock_guard guard(gazeThread.mutex);
    if (!gazeThread.lookups)
        return;
    logf("gaze thread: %.0f lookups/s, xrLocateSpace %.3f ms avg, %.3f ms max (off the game's render thread)",
         seconds > 0 ? gazeThread.lookups / seconds : 0.0, gazeThread.lookupMs / gazeThread.lookups, gazeThread.lookupMaxMs);
    gazeThread.lookups = 0;
    gazeThread.lookupMs = gazeThread.lookupMaxMs = 0;
}

}  // namespace simqvfr::layer
