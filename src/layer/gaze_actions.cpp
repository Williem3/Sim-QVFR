// Eye gaze through OpenXR actions: head spaces, the reference-space hooks, the menu's controller profiles,
// the gaze action set, and the PollEvent and SyncActions hooks.
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"
#include "xr.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

constexpr XrDuration kSceneLocateRecentNs = 1'000'000'000;

bool attachedAlone = false;  // gaze_attach_alone attached the layer's set by itself (under gaze.mutex)

// The sessions alive in the runtime, whether action sets are attached to each (by the game or the layer alone), and an
// interaction profile change held back for one not attached yet (layerPollEvent). Its own lock: xrPollEvent may run on
// another thread than xrCreateSession / xrDestroySession / xrAttachSessionActionSets.
struct ProfileSession {
    bool attached = false;
    bool held = false;  // a change for it held back before its attach: delivered once after it
    XrEventDataInteractionProfileChanged event{XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED};
};
struct ProfileSessions {
    std::mutex mutex;
    std::vector<std::pair<XrSession, ProfileSession>> live;
    ProfileSession* find(XrSession s) {
        for (auto& [session, state] : live)
            if (session == s)
                return &state;
        return nullptr;
    }
} profileSessions;

}  // namespace

void profile_events_session_created(XrSession session) {
    std::lock_guard guard(profileSessions.mutex);
    if (!profileSessions.find(session))
        profileSessions.live.push_back({session, ProfileSession{}});
}

void profile_events_session_destroyed(XrSession session) {
    std::lock_guard guard(profileSessions.mutex);
    std::erase_if(profileSessions.live, [session](const auto& entry) { return entry.first == session; });
}

void profile_events_attached(XrSession session) {
    std::lock_guard guard(profileSessions.mutex);
    if (ProfileSession* s = profileSessions.find(session))
        s->attached = true;
}

// True when the gaze is not taken from this xrLocateViews: it locates in a head-locked space while the
// game also locates in a scene space.
bool gaze_skips_space(XrSpace space, XrTime time) {
    std::lock_guard guard(headSpaces.mutex);
    const bool headLocked = std::find(headSpaces.view.begin(), headSpaces.view.end(), space) != headSpaces.view.end();
    if (!headLocked) {
        headSpaces.sceneLocated = time;
        return false;
    }
    const XrDuration since = time - headSpaces.sceneLocated;
    const bool skip = headSpaces.sceneLocated != 0 && since > -kSceneLocateRecentNs && since < kSceneLocateRecentNs;
    if (skip && !headSpaces.skipLogged) {
        headSpaces.skipLogged = true;
        log_line("gaze: the game also locates its views in a head-locked (VIEW) space; the gaze follows only its "
                 "scene-space calls");
    }
    return skip;
}

XrResult XRAPI_CALL layerCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo* info, XrSpace* space) {
    const XrResult r = next.CreateReferenceSpace(session, info, space);
    if (XR_SUCCEEDED(r) && info && space) {
        submit_trace_game_space(*space);
        game->reference_space_created(*space, info->referenceSpaceType);
    }
    if (XR_SUCCEEDED(r) && info && space && info->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_VIEW) {
        std::lock_guard guard(headSpaces.mutex);
        headSpaces.view.push_back(*space);
    }
    return r;
}

XrResult XRAPI_CALL layerDestroySpace(XrSpace space) {
    framegen_space_destroyed(space);  // a kept frame in that space isn't shown again (the runtime: an invalid handle)
    {
        std::lock_guard guard(headSpaces.mutex);
        std::erase(headSpaces.view, space);
    }
    {
        // The gaze thread locates against the space the game last located its views in: it is let go here, after any
        // lookup on it has returned (locateMutex), so none runs on a destroyed space; the next xrLocateViews sets another.
        std::lock_guard locating(gazeThread.locateMutex);
        {
            std::lock_guard guard(gazeThread.mutex);
            if (gazeThread.base == space) {
                gazeThread.base = XR_NULL_HANDLE;
                gazeThread.directionTime = 0;  // its gaze was in that space
            }
        }
        std::lock_guard guard(gaze.mutex);  // the layer's own action spaces (never the game's to destroy, but cheap)
        if (gaze.space == space)
            gaze.space = XR_NULL_HANDLE;
        if (gaze.gameSpace == space)
            gaze.gameSpace = XR_NULL_HANDLE;
    }
    return next.DestroySpace(space);
}

XrVector3f rotate(const XrQuaternionf& q, const XrVector3f& v) {
    // v + 2w(u x v) + 2u x (u x v), u = q.xyz
    const XrVector3f u{q.x, q.y, q.z};
    auto cross = [](const XrVector3f& a, const XrVector3f& b) {
        return XrVector3f{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    const XrVector3f t = cross(u, v);
    const XrVector3f t2{2 * t.x, 2 * t.y, 2 * t.z};
    const XrVector3f c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

namespace {

// Controller profiles for the settings menu: left stick (or pad) click opens and closes it, the right
// stick (or pad) selects and steps. Core profiles only: one that needs an extension ACE does not
// enable (HP's) is refused. Pimax controllers report as Touch controllers.
struct MenuProfile {
    const char* profile;
    const char* toggle;
    const char* navigate;
};

constexpr MenuProfile kMenuProfiles[] = {
    {"/interaction_profiles/oculus/touch_controller", "/user/hand/left/input/thumbstick/click",
     "/user/hand/right/input/thumbstick"},
    {"/interaction_profiles/valve/index_controller", "/user/hand/left/input/thumbstick/click",
     "/user/hand/right/input/thumbstick"},
    {"/interaction_profiles/microsoft/motion_controller", "/user/hand/left/input/thumbstick/click",
     "/user/hand/right/input/thumbstick"},
    {"/interaction_profiles/htc/vive_controller", "/user/hand/left/input/trackpad/click",
     "/user/hand/right/input/trackpad"},
};

}  // namespace

// Gaze (and menu) actions. Also with gaze off at launch, so gaze can be turned on live.
void gaze_init(XrInstance instance, bool extensionEnabled) {
    {
        // Handles and suggestions belong to one instance. ACE creates a short-lived instance before its
        // real one, and an action from the destroyed instance in the real one's suggestion made the
        // Pimax runtime read freed memory in xrSuggestInteractionProfileBindings (start-up crash).
        std::lock_guard guard(gaze.mutex);
        gaze.instance = XR_NULL_HANDLE;
        gaze.set = XR_NULL_HANDLE;
        gaze.action = gaze.menuToggle = gaze.menuNavigate = XR_NULL_HANDLE;
        gaze.profile = gaze.pose = XR_NULL_PATH;
        gaze.gameAction = XR_NULL_HANDLE;
        gaze.gameSpace = XR_NULL_HANDLE;
        gaze.syncFailLogged = false;
        gaze.bindings.clear();
        gaze.profileSuggested.clear();
        gaze.suggested = gaze.attached = gaze.syncsOwn = false;
        attachedAlone = false;
        gaze.appSyncs = gaze.lapseSyncs = 0;
        gaze.appSyncQpc = 0;
        gaze.appSets.clear();
        gaze.space = XR_NULL_HANDLE;
        gaze.extensionEnabled = extensionEnabled;
    }
    // The game's quad view session (offered_quad.cpp) places its focus views on the gaze too, whatever mode says (ACE 0.10:
    // the old route's fingerprint fails, mode is off, and without this the gaze set was never made: box stuck ahead).
    // [quad] gaze changes live, so the set is made whatever it says now.
    if ((!experiment.composing() && !game->wants_gaze() && !offeredQuad.active) || !next.CreateActionSet)
        return;
    XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(setInfo.actionSetName, "simqvfr_gaze");
    strcpy_s(setInfo.localizedActionSetName, "Sim-QVFR gaze");
    XrActionCreateInfo actionInfo{XR_TYPE_ACTION_CREATE_INFO};
    actionInfo.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy_s(actionInfo.actionName, "gaze");
    strcpy_s(actionInfo.localizedActionName, "Gaze");
    std::lock_guard guard(gaze.mutex);
    gaze.instance = instance;
    XrResult r = next.StringToPath(instance, "/interaction_profiles/ext/eye_gaze_interaction", &gaze.profile);
    if (XR_SUCCEEDED(r))
        r = next.StringToPath(instance, "/user/eyes_ext/input/gaze_ext/pose", &gaze.pose);
    if (XR_SUCCEEDED(r))
        r = next.CreateActionSet(instance, &setInfo, &gaze.set);
    if (XR_SUCCEEDED(r))
        r = next.CreateAction(gaze.set, &actionInfo, &gaze.action);
    if (XR_FAILED(r)) {
        logf("gaze: action setup failed (%d); focus box stays centred", r);
        gaze.set = XR_NULL_HANDLE;
        runtime_info(L"eye_tracking", L"0");
        return;
    }
    gaze.bindings[gaze.profile].push_back({gaze.action, gaze.pose});
    log_line("gaze: action set created");
    // The settings menu's controller actions; without them the menu still works from the keyboard.
    XrActionCreateInfo toggleInfo{XR_TYPE_ACTION_CREATE_INFO};
    toggleInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    strcpy_s(toggleInfo.actionName, "settings_menu");
    strcpy_s(toggleInfo.localizedActionName, "Sim-QVFR settings menu");
    XrActionCreateInfo navigateInfo{XR_TYPE_ACTION_CREATE_INFO};
    navigateInfo.actionType = XR_ACTION_TYPE_VECTOR2F_INPUT;
    strcpy_s(navigateInfo.actionName, "settings_navigate");
    strcpy_s(navigateInfo.localizedActionName, "Sim-QVFR settings navigate");
    if (XR_FAILED(next.CreateAction(gaze.set, &toggleInfo, &gaze.menuToggle)) ||
        XR_FAILED(next.CreateAction(gaze.set, &navigateInfo, &gaze.menuNavigate))) {
        log_line("settings menu: controller actions failed; keyboard only");
        gaze.menuToggle = gaze.menuNavigate = XR_NULL_HANDLE;
        return;
    }
    for (const MenuProfile& p : kMenuProfiles) {
        XrPath profile = XR_NULL_PATH, toggle = XR_NULL_PATH, navigate = XR_NULL_PATH;
        if (XR_SUCCEEDED(next.StringToPath(instance, p.profile, &profile)) &&
            XR_SUCCEEDED(next.StringToPath(instance, p.toggle, &toggle)) &&
            XR_SUCCEEDED(next.StringToPath(instance, p.navigate, &navigate))) {
            gaze.bindings[profile].push_back({gaze.menuToggle, toggle});
            gaze.bindings[profile].push_back({gaze.menuNavigate, navigate});
        }
    }
}

// A path's name for the log ("?" when the runtime cannot say).
std::string path_name(XrInstance instance, XrPath path) {
    char name[XR_MAX_PATH_LENGTH] = "?";
    uint32_t length = 0;
    if (next.PathToString)
        next.PathToString(instance, path, sizeof(name), &length, name);
    return name;
}

XrResult XRAPI_CALL layerSuggestInteractionProfileBindings(XrInstance instance,
                                                          const XrInteractionProfileSuggestedBinding* suggested) {
    std::lock_guard guard(gaze.mutex);
    if (suggested)
        logf("input: the game suggests %u binding(s) for %s", suggested->countSuggestedBindings,
             path_name(instance, suggested->interactionProfile).c_str());
    const auto own = suggested ? gaze.bindings.find(suggested->interactionProfile) : gaze.bindings.end();
    if (!gaze.set || own == gaze.bindings.end())
        return next.SuggestInteractionProfileBindings(instance, suggested);
    std::vector<XrActionSuggestedBinding> bindings(suggested->suggestedBindings,
                                                   suggested->suggestedBindings + suggested->countSuggestedBindings);
    if (suggested->interactionProfile == gaze.profile)
        for (const XrActionSuggestedBinding& b : bindings)
            if (b.binding == gaze.pose && b.action != gaze.action)
                gaze.gameAction = b.action;
    bindings.insert(bindings.end(), own->second.begin(), own->second.end());
    XrInteractionProfileSuggestedBinding merged = *suggested;
    merged.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
    merged.suggestedBindings = bindings.data();
    XrResult r = next.SuggestInteractionProfileBindings(instance, &merged);
    logf("input: added %zu layer binding(s) to the game's %u, result=%d", own->second.size(),
         suggested->countSuggestedBindings, r);
    if (XR_FAILED(r))
        return next.SuggestInteractionProfileBindings(instance, suggested);
    gaze.profileSuggested[suggested->interactionProfile] = true;
    gaze.suggested |= suggested->interactionProfile == gaze.profile;
    return r;
}

namespace {

// The layer's own bindings for every profile the game suggested nothing for. Under gaze.mutex.
void suggest_own_bindings() {
    for (const auto& [profile, bindings] : gaze.bindings) {
        if (gaze.profileSuggested[profile])
            continue;
        XrInteractionProfileSuggestedBinding own{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        own.interactionProfile = profile;
        own.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
        own.suggestedBindings = bindings.data();
        const XrResult r = next.SuggestInteractionProfileBindings(gaze.instance, &own);
        gaze.profileSuggested[profile] = XR_SUCCEEDED(r);
        if (profile == gaze.profile)
            gaze.suggested = XR_SUCCEEDED(r);
        logf("input: suggested the layer's own %zu binding(s) for %s, result=%d", bindings.size(),
             path_name(gaze.instance, profile).c_str(), r);
    }
}

}  // namespace

// A game with no OpenXR input of its own (GameAdapter::attaches_action_sets): the layer's set attached by itself, once
// per session, at xrBeginSession.
void gaze_attach_alone(XrSession session) {
    std::lock_guard guard(gaze.mutex);
    if (!gaze.set || gaze.attached || !next.AttachSessionActionSets)
        return;
    suggest_own_bindings();
    XrSessionActionSetsAttachInfo info{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    info.countActionSets = 1;
    info.actionSets = &gaze.set;
    const XrResult r = next.AttachSessionActionSets(session, &info);
    logf("gaze: attached alone (the game attached no action sets), result=%d", r);
    gaze.attached = attachedAlone = gaze.syncsOwn = XR_SUCCEEDED(r);
    if (XR_SUCCEEDED(r))
        profile_events_attached(session);
}

namespace {

XrResult attach_session_action_sets(XrSession session, const XrSessionActionSetsAttachInfo* info) {
    std::lock_guard guard(gaze.mutex);
    if (attachedAlone) {  // the adapter said the game wouldn't: its own attach fails (one per session)
        const XrResult r = next.AttachSessionActionSets(session, info);
        logf("gaze: the game attaches %u action set(s) of its own after the layer attached its gaze alone: result=%d "
             "(GameAdapter::attaches_action_sets is wrong for this game)",
             info ? info->countActionSets : 0, r);
        return r;
    }
    if (!gaze.set || !info)
        return next.AttachSessionActionSets(session, info);
    // Profiles the game suggested nothing for: the layer's bindings alone.
    suggest_own_bindings();
    std::vector<XrActionSet> sets(info->actionSets, info->actionSets + info->countActionSets);
    sets.push_back(gaze.set);
    XrSessionActionSetsAttachInfo merged = *info;
    merged.countActionSets = static_cast<uint32_t>(sets.size());
    merged.actionSets = sets.data();
    XrResult r = next.AttachSessionActionSets(session, &merged);
    logf("gaze: attached with the game's %u action set(s), result=%d", info->countActionSets, r);
    if (XR_SUCCEEDED(r)) {
        gaze.attached = true;
        return r;
    }
    return next.AttachSessionActionSets(session, info);
}

}  // namespace

XrResult XRAPI_CALL layerAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* info) {
    const XrResult r = attach_session_action_sets(session, info);
    if (XR_SUCCEEDED(r))
        profile_events_attached(session);  // xrGetCurrentInteractionProfile is legal on it from here
    return r;
}

void gaze_session_created(XrInstance instance, XrSystemId system) {
    bool extension = false;
    {
        std::lock_guard guard(gaze.mutex);
        gaze.sessionState = XR_SESSION_STATE_UNKNOWN;
        gaze.visibleQpc = 0;
        gaze.everFocused = gaze.unfocusedLogged = false;
        gaze.focusedQueries = 0;
        gaze.wantedQueries = 0;
        extension = gaze.extensionEnabled && gaze.set;
    }
    runtime_info(L"session_focus", L"");  // this launch's answer, not the last one's (VISIBLE: 0, FOCUSED: 1)
    // The same for the tracker's verdict: a "0" from an earlier session is not this one's, and stood in the launcher
    // until a session tracked (empty: not known; "1" at the first tracked sample, "0" at the session's end).
    runtime_info(L"eye_tracking", L"");
    if (!extension)
        return;
    // The system's eye gaze support: a runtime can list the extension for a headset with no eye tracker.
    PFN_xrVoidFunction function = nullptr;
    if (!next.GetInstanceProcAddr ||
        XR_FAILED(next.GetInstanceProcAddr(instance, "xrGetSystemProperties", &function)) || !function)
        return;
    XrSystemEyeGazeInteractionPropertiesEXT eyeGaze{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES};
    properties.next = &eyeGaze;
    const XrResult r = reinterpret_cast<PFN_xrGetSystemProperties>(function)(instance, system, &properties);
    if (XR_SUCCEEDED(r))
        logf("gaze: the system (%s) %s eye gaze interaction", properties.systemName,
             eyeGaze.supportsEyeGazeInteraction ? "supports" : "does NOT support");
    else
        logf("gaze: the system's eye gaze support unknown (xrGetSystemProperties %d)", r);
}

namespace {

constexpr int64_t kUnfocusedLogMs = 10'000;  // VISIBLE this long without FOCUSED: logged once

// The session's state for the gaze: FOCUSED (actions active) or not. From layerPollEvent.
void gaze_session_state(XrSessionState state) {
    bool focusedFirst = false, visibleFirst = false;
    {
        std::lock_guard guard(gaze.mutex);
        gaze.sessionState = state;
        if (state == XR_SESSION_STATE_FOCUSED) {
            focusedFirst = !gaze.everFocused;
            if (focusedFirst)
                gaze.focusedQueries = gaze.queries;
            gaze.everFocused = true;
            gaze.visibleQpc = 0;
        } else if (state == XR_SESSION_STATE_VISIBLE) {
            gaze.visibleQpc = qpc_now();
            visibleFirst = !gaze.everFocused;
        } else {
            gaze.visibleQpc = 0;
        }
    }
    if (focusedFirst)
        runtime_info(L"session_focus", L"1");
    else if (visibleFirst)
        runtime_info(L"session_focus", L"0");
}

// Once: the session VISIBLE for kUnfocusedLogMs and never FOCUSED (checked at every xrPollEvent).
void gaze_unfocused_check() {
    bool log = false;
    {
        std::lock_guard guard(gaze.mutex);
        if (gaze.everFocused || gaze.unfocusedLogged || !gaze.visibleQpc ||
            qpc_now() - gaze.visibleQpc < qpc_ms(kUnfocusedLogMs))
            return;
        gaze.unfocusedLogged = log = true;
    }
    if (log)
        logf("session state: VISIBLE for %lld s and never FOCUSED: the runtime keeps input focus from the game, so "
             "OpenXR actions (the eye gaze among them) stay inactive and the focus area stays in the centre (a "
             "dashboard, overlay or other app holding focus?)",
             static_cast<long long>(kUnfocusedLogMs / 1000));
}

// What becomes of an interaction profile change on its way to the game.
enum class ProfileChange { Pass, Dropped, Held };

// An interaction profile change the game could not act on: for a session not alive (destroyed, or never created through
// the layer) it is dropped; for a live session with no action sets attached yet (xrGetCurrentInteractionProfile must
// return XR_ERROR_ACTIONSET_NOT_ATTACHED there) it is held back when holdUnattached, and given to the game once after
// the attach (profile_change_release). `liveSession` gets a live session's handle, for the log.
ProfileChange profile_change_filter(const XrEventDataInteractionProfileChanged& e, bool holdUnattached,
                                    XrSession& liveSession) {
    std::lock_guard guard(profileSessions.mutex);
    liveSession = profileSessions.live.empty() ? XR_NULL_HANDLE : profileSessions.live.back().first;
    ProfileSession* s = profileSessions.find(e.session);
    if (!s)
        return ProfileChange::Dropped;
    if (s->attached || !holdUnattached)
        return ProfileChange::Pass;
    s->held = true;
    s->event = e;
    s->event.next = nullptr;
    return ProfileChange::Held;
}

// A change held back for a session that has attached since: written into the game's buffer (true), once.
bool profile_change_release(XrEventDataBuffer* event, XrSession& session) {
    std::lock_guard guard(profileSessions.mutex);
    for (auto& [handle, s] : profileSessions.live) {
        if (!s.attached || !s.held)
            continue;
        s.held = false;
        session = handle;
        std::memcpy(event, &s.event, sizeof(s.event));
        return true;
    }
    return false;
}

// A change the runtime gives itself for a session after its attach: the held one is no longer needed.
void profile_change_delivered(XrSession session) {
    std::lock_guard guard(profileSessions.mutex);
    if (ProfileSession* s = profileSessions.find(session))
        s->held = false;
}

constexpr int kProfileChangesSkippedMax = 64;  // a runtime that never empties its queue can't keep the game here

}  // namespace

// Session state and interaction profile changes, for the log (actions are only active while the session is FOCUSED).
// An interaction profile change the game could not act on is not given to it (profile_change_filter); the call returns
// the runtime's next event in its place. OpenComposite takes every such change for its live session and aborts the game
// when xrGetCurrentInteractionProfile fails (Assetto Corsa, 2026-12-06: XR_ERROR_ACTIONSET_NOT_ATTACHED right after
// its third session began, before that session attached). A change for a session that is not alive is dropped for every
// game; one held back until the attach only for a game reaching OpenXR through OpenComposite (GameInfo::openComposite).
XrResult XRAPI_CALL layerPollEvent(XrInstance instance, XrEventDataBuffer* event) {
    const games::GameInfo* info = game ? game->info() : nullptr;
    const bool holdUnattached = info && info->openComposite;
    const void* gameNext = event ? event->next : nullptr;
    XrResult r = XR_EVENT_UNAVAILABLE;
    for (int skipped = 0;; ++skipped) {
        if (skipped == kProfileChangesSkippedMax) {
            r = XR_EVENT_UNAVAILABLE;
            break;
        }
        if (skipped > 0) {  // the game's buffer as it gave it: the runtime takes only XR_TYPE_EVENT_DATA_BUFFER
            event->type = XR_TYPE_EVENT_DATA_BUFFER;
            event->next = gameNext;
        }
        r = next.PollEvent(instance, event);
        if (r != XR_SUCCESS || !event || event->type != XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED)
            break;
        const auto& change = *reinterpret_cast<const XrEventDataInteractionProfileChanged*>(event);
        XrSession liveSession = XR_NULL_HANDLE;
        const ProfileChange what = profile_change_filter(change, holdUnattached, liveSession);
        if (what == ProfileChange::Pass) {
            profile_change_delivered(change.session);
            break;
        }
        if (what == ProfileChange::Dropped)
            logf("input: an interaction profile change for session %p held back from the game: that session is not "
                 "alive (destroyed; the live one is %p), so the game would query the wrong session",
                 static_cast<void*>(change.session), static_cast<void*>(liveSession));
        else
            logf("input: an interaction profile change for session %p held back until its action sets are attached "
                 "(xrGetCurrentInteractionProfile can't answer before; OpenComposite aborts on that)",
                 static_cast<void*>(change.session));
    }
    if (r == XR_EVENT_UNAVAILABLE && event) {
        XrSession released = XR_NULL_HANDLE;
        if (profile_change_release(event, released)) {
            r = XR_SUCCESS;
            logf("input: the interaction profile change held back for session %p given to the game after its attach",
                 static_cast<void*>(released));
        }
    }
    if (r == XR_SUCCESS && event) {
        if (event->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            static const char* const kStates[] = {"UNKNOWN", "IDLE", "READY", "SYNCHRONIZED", "VISIBLE",
                                                  "FOCUSED", "STOPPING", "LOSS_PENDING", "EXITING"};
            const auto& changed = *reinterpret_cast<const XrEventDataSessionStateChanged*>(event);
            const XrSessionState state = changed.state;
            logf("session state: %s", state >= 0 && state < 9 ? kStates[state] : "?");
            gaze_session_state(state);
            hang_watch_session_state(changed.session, state);
        } else if (event->type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            logf("input: interaction profile changed (session %p)",
                 static_cast<void*>(reinterpret_cast<const XrEventDataInteractionProfileChanged*>(event)->session));
        }
    }
    gaze_unfocused_check();
    return r;
}

namespace {

// The game's last xrSyncActions this long ago: it has stopped. Well over a slow frame or a hitch, as a sync by the
// layer takes the "changed since the last sync" flags of the game's own actions.
constexpr int64_t kGameSyncLapseMs = 250;

}  // namespace

bool layer_syncs_actions(int64_t now) {
    if (gaze.appSyncs == 0)
        return true;
    // Not FOCUSED: every action is inactive whoever syncs, and many games don't sync then.
    return gaze.sessionState == XR_SESSION_STATE_FOCUSED && now - gaze.appSyncQpc >= qpc_ms(kGameSyncLapseMs);
}

void sync_actions(XrSession session) {
    if (gaze.appSyncs > 0 && gaze.lapseSyncs++ == 0)
        logf("gaze: the game stopped syncing its actions (%llu syncs, none for %lld ms): the layer syncs them itself, "
             "its own set with the game's %zu",
             static_cast<unsigned long long>(gaze.appSyncs), static_cast<long long>(kGameSyncLapseMs),
             gaze.appSets.size());
    std::vector<XrActiveActionSet> sets = gaze.appSets;
    sets.push_back({gaze.set, XR_NULL_PATH});
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = static_cast<uint32_t>(sets.size());
    sync.activeActionSets = sets.data();
    if (XR_FAILED(next.SyncActions(session, &sync)) && !gaze.appSets.empty()) {
        gaze.appSets.clear();  // until the game syncs again
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &sets.back();
        next.SyncActions(session, &sync);
    }
}

// A set the game destroys is not synced any more by sync_actions.
XrResult XRAPI_CALL layerDestroyActionSet(XrActionSet set) {
    std::lock_guard guard(gaze.mutex);
    std::erase_if(gaze.appSets, [set](const XrActiveActionSet& a) { return a.actionSet == set; });
    return next.DestroyActionSet(set);
}

XrResult XRAPI_CALL layerSyncActions(XrSession session, const XrActionsSyncInfo* info) {
    std::lock_guard guard(gaze.mutex);
    if (!gaze.attached || !info)
        return next.SyncActions(session, info);
    ++gaze.appSyncs;
    gaze.appSyncQpc = qpc_now();
    gaze.appSets.assign(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
    if (!gaze.syncLogged) {  // what the game syncs: a subaction path other than null leaves that set's other actions out
        gaze.syncLogged = true;
        std::string list;
        for (uint32_t i = 0; i < info->countActiveActionSets; ++i) {
            const XrActiveActionSet& a = info->activeActionSets[i];
            char entry[64];
            std::snprintf(entry, sizeof(entry), "%s%p ", i ? ", " : "", static_cast<void*>(a.actionSet));
            list += entry;
            list += a.subactionPath == XR_NULL_PATH ? std::string("(all)") : path_name(gaze.instance, a.subactionPath);
        }
        logf("gaze: the game syncs %u action set(s): %s; next %p", info->countActiveActionSets, list.c_str(), info->next);
    }
    std::vector<XrActiveActionSet> sets(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
    sets.push_back({gaze.set, XR_NULL_PATH});
    XrActionsSyncInfo merged = *info;
    merged.countActiveActionSets = static_cast<uint32_t>(sets.size());
    merged.activeActionSets = sets.data();
    const XrResult r = next.SyncActions(session, &merged);
    if (XR_FAILED(r) && !gaze.syncFailLogged) {
        gaze.syncFailLogged = true;
        logf("gaze: the game's xrSyncActions with the layer's set failed (%d; the game's %u set(s)); synced without it",
             r, info->countActiveActionSets);
    }
    return XR_SUCCEEDED(r) ? r : next.SyncActions(session, info);
}

}  // namespace simqvfr::layer
