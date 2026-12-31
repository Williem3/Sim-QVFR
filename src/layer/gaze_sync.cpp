// The syncs of the gaze's action set (it also has the settings menu's controller actions): along with the game's
// xrSyncActions, or by the layer itself while the game makes none, as often as the runtime needs it (quad/gaze_sync.h).
// The runtime's calls are made under gaze.syncMutex, never under gaze.mutex.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"
#include "xr.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

// The game's last xrSyncActions this long ago: it has stopped. Well over a slow frame or a hitch, as a sync by the
// layer takes the "changed since the last sync" flags of the game's own actions.
constexpr int64_t kGameSyncLapseMs = 250;

// OpenComposite's action set for finding controllers. Until one is on it syncs that set alone, twice a frame on the
// render thread, and only waits for the event of a new interaction profile, which any sync of the set brings.
constexpr char kControllerQuerySet[] = "opencomposite-internal-info-set";
// Its query is answered with the last sync's result while the layer's own sync is younger than this: over the longest
// time between two of them.
constexpr int64_t kQueryAnswerMs = static_cast<int64_t>(1.5 * GazeSync::kEveryMs);

// The settings menu's controller states are at most about this old while a controller is on (a press or a push lasts far
// longer). The gaze lookups sync a little earlier, so that they stay under it at the next lookup.
constexpr int64_t kMenuSyncMs = 25, kMenuLookupSyncMs = 20;
constexpr int64_t kMenuReadsRecentMs = 250;  // the menu read a controller that is on
constexpr int64_t kLookupsRunMs = 100;       // the last gaze lookup this recent: the lookups go on

double ms_of(int64_t qpc) {
    return static_cast<double>(qpc) * 1000 / static_cast<double>(qpc_ms(1000));
}

bool recent(int64_t at, int64_t now, int64_t ms) {
    return at != 0 && now - at < qpc_ms(ms);
}

// gaze.syncSets to the runtime. Under gaze.syncMutex; `guard` (gaze.mutex) is let go for the call. When they fail with
// the layer's set or the game's among them, `fallback` instead (null: none), and `failed` is the first result.
XrResult runtime_sync(XrSession session, std::unique_lock<std::mutex>& guard, SyncBy by, const void* infoNext,
                      const XrActionsSyncInfo* fallback, XrResult& failed) {
    guard.unlock();
    XrActionsSyncInfo info{XR_TYPE_ACTIONS_SYNC_INFO};
    info.next = infoNext;
    info.countActiveActionSets = static_cast<uint32_t>(gaze.syncSets.size());
    info.activeActionSets = gaze.syncSets.data();
    const int64_t start = qpc_now();
    XrResult r = next.SyncActions(session, &info);
    failed = XR_FAILED(r) ? r : XR_SUCCESS;
    if (XR_FAILED(r) && fallback) r = next.SyncActions(session, fallback);
    const double ms = ms_of(qpc_now() - start);
    guard.lock();
    gaze.syncResult = r;
    GazeSyncTimes& times = gaze.syncTimes[static_cast<int>(by)];
    ++times.count;
    times.ms += ms;
    times.maxMs = std::max(times.maxMs, ms);
    return r;
}

// The layer's own sync: its set with the game's last ones, alone if that fails. Under both locks, as runtime_sync.
XrResult layer_sync(XrSession session, std::unique_lock<std::mutex>& guard, SyncBy by) {
    ++gaze.layerSyncs;
    if (gaze.appSyncs > 0 && !gaze.lapseLogged) {
        gaze.lapseLogged = true;
        logf(
            "gaze: the game stopped syncing its actions (%llu syncs, none for %lld ms): the layer syncs them itself, "
            "its own set with the game's %zu",
            static_cast<unsigned long long>(gaze.appSyncs), static_cast<long long>(kGameSyncLapseMs),
            gaze.appSets.size());
    }
    gaze.syncSets.assign(gaze.appSets.begin(), gaze.appSets.end());
    const XrActiveActionSet own{gaze.set, XR_NULL_PATH};
    gaze.syncSets.push_back(own);
    XrActionsSyncInfo alone{XR_TYPE_ACTIONS_SYNC_INFO};
    alone.countActiveActionSets = 1;
    alone.activeActionSets = &own;
    XrResult failed = XR_SUCCESS;
    const XrResult r = runtime_sync(session, guard, by, nullptr, gaze.syncSets.size() > 1 ? &alone : nullptr, failed);
    if (XR_FAILED(failed)) gaze.appSets.clear();  // until the game syncs again
    gaze.layerSyncQpc = qpc_now();
    return r;
}

// A sync by the layer's lookups is due: for the gaze, or for the settings menu reading a controller. Under gaze.mutex.
bool lookup_sync_due(int64_t now) {
    if (!gaze.attached || !layer_syncs_actions(now)) return false;
    return gaze.sync.due(ms_of(now)) ||
           (recent(gaze.menuReadsQpc, now, kMenuReadsRecentMs) && !recent(gaze.layerSyncQpc, now, kMenuLookupSyncMs));
}

// Only OpenComposite's set for finding controllers: not the game's input. Under gaze.mutex.
bool controller_query(const XrActionsSyncInfo& info) {
    if (!gaze.querySet || info.countActiveActionSets == 0) return false;
    return std::all_of(info.activeActionSets, info.activeActionSets + info.countActiveActionSets,
                       [](const XrActiveActionSet& a) { return a.actionSet == gaze.querySet; });
}

bool same_as_last_sets(const XrActionsSyncInfo& info) {
    return std::equal(gaze.appSets.begin(), gaze.appSets.end(), info.activeActionSets,
                      info.activeActionSets + info.countActiveActionSets,
                      [](const XrActiveActionSet& a, const XrActiveActionSet& b) {
                          return a.actionSet == b.actionSet && a.subactionPath == b.subactionPath;
                      });
}

// OpenComposite's query answered with the last sync's result: the layer syncs itself and carries the query's sets.
// Takes only gaze.mutex, so the render thread doesn't wait for a sync on the gaze thread either.
bool answer_query(const XrActionsSyncInfo& info, XrResult& result) {
    std::lock_guard guard(gaze.mutex);
    const int64_t now = qpc_now();
    if (!gaze.attached || info.next || !controller_query(info) || !same_as_last_sets(info) ||
        !layer_syncs_actions(now) || !recent(gaze.layerSyncQpc, now, kQueryAnswerMs) ||
        (gaze.syncResult != XR_SUCCESS && gaze.syncResult != XR_SESSION_NOT_FOCUSED))
        return false;
    result = gaze.syncResult;
    if (gaze.queriesAnswered++ == 0)
        log_line(
            "gaze sync: OpenComposite syncs only to find controllers; the layer's own syncs carry its set, and it "
            "gets their result from now on");
    return true;
}

void log_change(GazeSync::Change change) {
    const GazeSync& s = gaze.sync;
    switch (change) {
        case GazeSync::Change::None:
            break;
        case GazeSync::Change::Fresh:
            logf(
                "gaze sync: the runtime's gaze is fresh without xrSyncActions (%d eye movements compared, %d with a "
                "jump at "
                "the sync): one sync a second from now on",
                s.movements(), s.jumps());
            break;
        case GazeSync::Change::Latched:
            logf(
                "gaze sync: the runtime's gaze is the one of the last xrSyncActions (%d eye movements compared, %d "
                "with a "
                "jump at the sync, the last by %.1f deg): one sync before every lookup",
                s.movements(), s.jumps(), s.last_jump_deg());
            break;
        case GazeSync::Change::Unclear:
            logf(
                "gaze sync: whether the runtime's gaze needs xrSyncActions is unclear (%d eye movements compared, %d "
                "with a "
                "jump at the sync): one sync before every lookup",
                s.movements(), s.jumps());
            break;
        case GazeSync::Change::Back:
            logf("gaze sync: the gaze jumped at the last syncs (by %.1f deg): one sync before every lookup again",
                 s.last_jump_deg());
            break;
    }
}

// What the game syncs, once: a subaction path other than null leaves that set's other actions out.
void log_game_sets(const XrActionsSyncInfo& info) {
    if (gaze.syncLogged) return;
    gaze.syncLogged = true;
    std::string list;
    for (uint32_t i = 0; i < info.countActiveActionSets; ++i) {
        const XrActiveActionSet& a = info.activeActionSets[i];
        char entry[64];
        std::snprintf(entry, sizeof(entry), "%s%p ", i ? ", " : "", static_cast<void*>(a.actionSet));
        list += entry;
        list += a.subactionPath == XR_NULL_PATH ? std::string("(all)") : path_name(gaze.instance, a.subactionPath);
    }
    logf("gaze: the game syncs %u action set(s): %s; next %p", info.countActiveActionSets, list.c_str(), info.next);
}

}  // namespace

bool layer_syncs_actions(int64_t now) {
    if (gaze.appSyncs == 0) return true;
    // Not FOCUSED: every action is inactive whoever syncs, and many games don't sync then.
    return gaze.sessionState == XR_SESSION_STATE_FOCUSED && now - gaze.appSyncQpc >= qpc_ms(kGameSyncLapseMs);
}

LookupSync sync_before_lookup(XrSession session, XrSpace space, XrSpace view, XrTime time, SyncBy by) {
    LookupSync sync;
    {
        std::lock_guard guard(gaze.mutex);
        const int64_t now = qpc_now();
        gaze.lookupQpc = now;
        if (!lookup_sync_due(now)) return sync;
    }
    std::lock_guard syncing(gaze.syncMutex);
    std::unique_lock guard(gaze.mutex);
    const int64_t now = qpc_now();
    if (!lookup_sync_due(now))  // synced by somebody else while this waited
        return sync;
    sync.atMs = ms_of(now);
    sync.compared = space && view && time && gaze.sync.compares(sync.atMs);
    if (sync.compared) {
        guard.unlock();
        XrSpaceLocation inView{XR_TYPE_SPACE_LOCATION};
        sync.before.ok = XR_SUCCEEDED(next.LocateSpace(space, view, time, &inView)) &&
                         (inView.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
        const XrVector3f d = rotate(inView.pose.orientation, {0, 0, -1});
        sync.before.dir[0] = d.x;
        sync.before.dir[1] = d.y;
        sync.before.dir[2] = d.z;
        guard.lock();
    }
    sync.focused = layer_sync(session, guard, by) == XR_SUCCESS;
    sync.synced = true;
    sync.wantsHead = gaze.sync.mode() != GazeSync::Mode::EveryLookup;
    return sync;
}

void sync_after_lookup(const LookupSync& sync, bool tracked, const XrVector3f* head) {
    if (!sync.synced) {
        gaze.sync.looked_up(tracked);
        return;
    }
    GazeLook after;
    after.ok = sync.focused && tracked && head;
    if (after.ok) {
        after.dir[0] = head->x;
        after.dir[1] = head->y;
        after.dir[2] = head->z;
    }
    log_change(gaze.sync.synced(sync.atMs, sync.compared ? &sync.before : nullptr, after));
    gaze.sync.looked_up(sync.focused && tracked);
}

void sync_for_menu(XrSession session) {
    const std::unique_lock syncing(gaze.syncMutex, std::try_to_lock);
    if (!syncing) return;  // one is under way on another thread
    std::unique_lock guard(gaze.mutex);
    const int64_t now = qpc_now();
    if (!gaze.attached || !gaze.menuToggle || !layer_syncs_actions(now) || recent(gaze.lookupQpc, now, kLookupsRunMs) ||
        recent(gaze.layerSyncQpc, now, kMenuSyncMs))
        return;
    layer_sync(session, guard, SyncBy::GameThread);
    gaze.sync.synced_elsewhere(ms_of(now));
}

XrResult XRAPI_CALL layerSyncActions(XrSession session, const XrActionsSyncInfo* info) {
    XrResult answer = XR_SUCCESS;
    if (info && answer_query(*info, answer)) return answer;
    std::lock_guard syncing(gaze.syncMutex);
    std::unique_lock guard(gaze.mutex);
    if (!gaze.attached || !info) {
        guard.unlock();
        return next.SyncActions(session, info);
    }
    if (controller_query(*info)) {
        ++gaze.querySyncs;
    } else {
        ++gaze.appSyncs;
        gaze.appSyncQpc = qpc_now();
    }
    if (!same_as_last_sets(*info))
        gaze.appSets.assign(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
    log_game_sets(*info);
    gaze.syncSets.assign(gaze.appSets.begin(), gaze.appSets.end());
    gaze.syncSets.push_back({gaze.set, XR_NULL_PATH});
    XrResult failed = XR_SUCCESS;
    const XrResult r = runtime_sync(session, guard, SyncBy::Game, info->next, info, failed);
    gaze.sync.synced_elsewhere(ms_of(qpc_now()));
    if (XR_FAILED(failed) && !gaze.syncFailLogged) {
        gaze.syncFailLogged = true;
        logf("gaze: the game's xrSyncActions with the layer's set failed (%d; the game's %u set(s)); synced without it",
             failed, info->countActiveActionSets);
    }
    return r;
}

// OpenComposite's set for finding controllers is known by its name.
XrResult XRAPI_CALL layerCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* info, XrActionSet* set) {
    const XrResult r = next.CreateActionSet(instance, info, set);
    if (XR_SUCCEEDED(r) && info && set &&
        std::strncmp(info->actionSetName, kControllerQuerySet, sizeof(info->actionSetName)) == 0) {
        std::lock_guard guard(gaze.mutex);
        gaze.querySet = *set;
    }
    return r;
}

// A set the game destroys is not synced any more by the layer.
XrResult XRAPI_CALL layerDestroyActionSet(XrActionSet set) {
    std::scoped_lock guard(gaze.syncMutex, gaze.mutex);
    if (std::erase_if(gaze.appSets, [set](const XrActiveActionSet& a) { return a.actionSet == set; }))
        gaze.sync.changed();
    if (gaze.querySet == set) gaze.querySet = XR_NULL_HANDLE;
    return next.DestroyActionSet(set);
}

void gaze_sync_reset() {
    gaze.appSyncs = gaze.layerSyncs = gaze.querySyncs = gaze.queriesAnswered = 0;
    gaze.appSyncQpc = gaze.layerSyncQpc = gaze.lookupQpc = gaze.menuReadsQpc = 0;
    gaze.lapseLogged = false;
    gaze.appSets.clear();
    gaze.sync = GazeSync{};
    gaze.syncResult = XR_SUCCESS;
    for (GazeSyncTimes& times : gaze.syncTimes) times = GazeSyncTimes{};
}

// For the log, every report: the runtime's xrSyncActions since the last one, by who made them.
void gaze_sync_report(double seconds) {
    static const char* const kBy[kSyncByCount] = {"the layer on the gaze thread", "the layer on the game's threads",
                                                  "the game"};
    std::lock_guard guard(gaze.mutex);
    std::string text;
    for (int i = 0; i < kSyncByCount; ++i) {
        GazeSyncTimes& times = gaze.syncTimes[i];
        if (!times.count) continue;
        char part[160];
        std::snprintf(part, sizeof(part), "%s%s %llu (%.1f/s, %.3f ms avg, %.3f ms max)", text.empty() ? "" : "; ",
                      kBy[i], static_cast<unsigned long long>(times.count), seconds > 0 ? times.count / seconds : 0.0,
                      times.ms / static_cast<double>(times.count), times.maxMs);
        text += part;
        times = GazeSyncTimes{};
    }
    if (text.empty()) return;
    logf(
        "gaze sync: xrSyncActions by %s; OpenComposite's queries for controllers: %llu answered by the layer, %llu by "
        "the runtime this session",
        text.c_str(), static_cast<unsigned long long>(gaze.queriesAnswered),
        static_cast<unsigned long long>(gaze.querySyncs));
}

}  // namespace simqvfr::layer
