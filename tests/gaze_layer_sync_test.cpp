// Offline check of the layer's xrSyncActions for the gaze (src/layer/gaze_sync.cpp) against a fake runtime whose gaze is
// fresh at every lookup or the one of the last sync: how often the layer syncs and on which thread, OpenComposite's
// query for controllers, a game with input of its own, the settings menu's controller, focus loss, a destroyed action set, and
// the render thread never waiting for a sync. The rules alone, on a clock: gaze_sync_test.
#include "layer/layer.h"
#include "../src/games/ac/game.h"
#include "games/identity_adapter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <timeapi.h>

#include "test_util.h"

namespace {

using namespace simqvfr;
using namespace simqvfr::layer;

const XrInstance kInstance = reinterpret_cast<XrInstance>(static_cast<uintptr_t>(0x11));
const XrSession kSession = reinterpret_cast<XrSession>(static_cast<uintptr_t>(0x5e5));
const XrSpace kBase = reinterpret_cast<XrSpace>(static_cast<uintptr_t>(0x200));
constexpr XrPath kLeft = 101, kRight = 102;

double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Where the fake eyes look, in degrees to the right: a jump of 20 degrees every kJumpMs.
constexpr double kJumpMs = 320;
double eyes_now() {
    return static_cast<int64_t>(now_ms() / kJumpMs) % 2 ? 10 : -10;
}

struct FakeRuntime {
    // Set by the test.
    std::atomic<bool> latches{false}, focused{true}, controllerOn{false}, pressed{false};
    std::atomic<int> syncMs{0};
    std::atomic<bool> refusesGameSets{false};
    // As of the last sync.
    std::atomic<double> latchedEyes{0};
    std::atomic<bool> latchedController{false}, latchedPressed{false}, latchedFocus{false};
    // What came.
    std::atomic<int> syncs{0}, mainSyncs{0}, inSync{0}, overlaps{0}, destroyedSynced{0};
    std::mutex mutex;
    std::vector<XrActiveActionSet> lastSets;
    std::vector<XrActionSet> destroyed;
    uintptr_t nextHandle = 0x1000;
    std::vector<XrEventDataBuffer> events;
} fake;
std::thread::id mainThread;

XrResult XRAPI_CALL fakeSync(XrSession, const XrActionsSyncInfo* info) {
    if (fake.inSync.fetch_add(1) != 0) ++fake.overlaps;
    if (const int ms = fake.syncMs) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    {
        std::lock_guard guard(fake.mutex);
        fake.lastSets.assign(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
        for (const XrActiveActionSet& a : fake.lastSets)
            fake.destroyedSynced +=
                static_cast<int>(std::count(fake.destroyed.begin(), fake.destroyed.end(), a.actionSet));
    }
    ++fake.syncs;
    fake.mainSyncs += std::this_thread::get_id() == mainThread;
    fake.latchedEyes = eyes_now();
    fake.latchedFocus = fake.focused.load();
    fake.latchedController = fake.controllerOn && fake.focused;
    fake.latchedPressed = fake.latchedController && fake.pressed;
    --fake.inSync;
    if (fake.refusesGameSets && info->countActiveActionSets > 1) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    return fake.latchedFocus ? XR_SUCCESS : XR_SESSION_NOT_FOCUSED;
}

XrResult XRAPI_CALL fakeLocateSpace(XrSpace, XrSpace, XrTime, XrSpaceLocation* location) {
    const double half = (fake.latches ? fake.latchedEyes.load() : eyes_now()) / 57.29577951308232 / 2;
    location->pose.orientation = {0, static_cast<float>(-std::sin(half)), 0, static_cast<float>(std::cos(half))};
    location->locationFlags =
        fake.latchedFocus ? XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT : 0;
    return XR_SUCCESS;
}

template <typename Handle>
Handle new_handle() {
    std::lock_guard guard(fake.mutex);
    return reinterpret_cast<Handle>(fake.nextHandle++);
}

void install_runtime() {
    next.SyncActions = fakeSync;
    next.LocateSpace = fakeLocateSpace;
    next.StringToPath = [](XrInstance, const char* text, XrPath* path) -> XrResult {
        *path = 1 + std::hash<std::string>{}(text) % 1'000'000;
        return XR_SUCCESS;
    };
    next.CreateActionSet = [](XrInstance, const XrActionSetCreateInfo*, XrActionSet* set) -> XrResult {
        *set = new_handle<XrActionSet>();
        return XR_SUCCESS;
    };
    next.DestroyActionSet = [](XrActionSet set) -> XrResult {
        std::lock_guard guard(fake.mutex);
        fake.destroyed.push_back(set);
        return XR_SUCCESS;
    };
    next.CreateAction = [](XrActionSet, const XrActionCreateInfo*, XrAction* action) -> XrResult {
        *action = new_handle<XrAction>();
        return XR_SUCCESS;
    };
    next.SuggestInteractionProfileBindings = [](XrInstance, const XrInteractionProfileSuggestedBinding*) -> XrResult {
        return XR_SUCCESS;
    };
    next.AttachSessionActionSets = [](XrSession, const XrSessionActionSetsAttachInfo*) -> XrResult {
        return XR_SUCCESS;
    };
    next.CreateActionSpace = [](XrSession, const XrActionSpaceCreateInfo*, XrSpace* space) -> XrResult {
        *space = new_handle<XrSpace>();
        return XR_SUCCESS;
    };
    next.CreateReferenceSpace = [](XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* space) -> XrResult {
        *space = new_handle<XrSpace>();
        return XR_SUCCESS;
    };
    next.DestroySpace = [](XrSpace) -> XrResult { return XR_SUCCESS; };
    next.GetActionStateBoolean = [](XrSession, const XrActionStateGetInfo*, XrActionStateBoolean* state) -> XrResult {
        state->isActive = fake.latchedController;
        state->currentState = fake.latchedPressed;
        return XR_SUCCESS;
    };
    next.GetActionStateVector2f = [](XrSession, const XrActionStateGetInfo*, XrActionStateVector2f* state) -> XrResult {
        state->isActive = fake.latchedController;
        state->currentState = {0, 0};
        return XR_SUCCESS;
    };
    next.GetCurrentInteractionProfile = [](XrSession, XrPath, XrInteractionProfileState* state) -> XrResult {
        state->interactionProfile = XR_NULL_PATH;
        return XR_SUCCESS;
    };
    next.PollEvent = [](XrInstance, XrEventDataBuffer* event) -> XrResult {
        std::lock_guard guard(fake.mutex);
        if (fake.events.empty()) return XR_EVENT_UNAVAILABLE;
        *event = fake.events.front();
        fake.events.erase(fake.events.begin());
        return XR_SUCCESS;
    };
}

void session_state(XrSessionState state) {
    fake.focused = state == XR_SESSION_STATE_FOCUSED;
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    auto& changed = reinterpret_cast<XrEventDataSessionStateChanged&>(event);
    changed.type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
    changed.next = nullptr;
    changed.session = kSession;
    changed.state = state;
    {
        std::lock_guard guard(fake.mutex);
        fake.events.push_back(event);
    }
    XrEventDataBuffer out{XR_TYPE_EVENT_DATA_BUFFER};
    layerPollEvent(kInstance, &out);
}

XrActionSet make_set(const char* name) {
    XrActionSetCreateInfo info{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(info.actionSetName, name);
    XrActionSet set = XR_NULL_HANDLE;
    layerCreateActionSet(kInstance, &info, &set);
    return set;
}

// A new session, its action sets attached with the layer's, in focus.
XrActionSet querySet = XR_NULL_HANDLE, inputSet = XR_NULL_HANDLE;
void start_session(bool latches, bool thread) {
    gaze_thread_stop();
    fake.latches = latches;
    fake.controllerOn = fake.pressed = fake.refusesGameSets = false;
    fake.syncMs = 0;
    experiment.gazeThread = thread;
    gaze_init(kInstance);
    querySet = make_set("opencomposite-internal-info-set");
    inputSet = make_set("game-input");
    const XrActionSet sets[] = {querySet, inputSet};
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 2;
    attach.actionSets = sets;
    layerAttachSessionActionSets(kSession, &attach);
    session_state(XR_SESSION_STATE_VISIBLE);
    session_state(XR_SESSION_STATE_FOCUSED);
}

XrResult game_sync(const std::vector<XrActiveActionSet>& sets, const void* infoNext = nullptr) {
    XrActionsSyncInfo info{XR_TYPE_ACTIONS_SYNC_INFO};
    info.next = infoNext;
    info.countActiveActionSets = static_cast<uint32_t>(sets.size());
    info.activeActionSets = sets.data();
    return layerSyncActions(kSession, &info);
}
XrResult query() {
    return game_sync({{querySet, kLeft}, {querySet, kRight}});
}

bool locate(XrVector3f& direction) {
    return gaze_now(kSession, kBase, static_cast<XrTime>(now_ms() * 1e6), direction);
}

XrFrameEndInfo menuStorage{XR_TYPE_FRAME_END_INFO};
std::vector<const XrCompositionLayerBaseHeader*> menuLayers;
void menu_tick() {
    const XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    menu_frame(kSession, &end, menuStorage, menuLayers);
}

// `ms` of frames of about 11 ms as a game through OpenComposite makes them; the runtime's syncs meanwhile.
struct Counts {
    int all = 0, main = 0;  // on every thread, on the game's own
    double seconds = 0, slowestCallMs = 0;
};
Counts frames(double ms, const std::function<void()>& each) {
    Counts c;
    const int all = fake.syncs, main = fake.mainSyncs;
    const double start = now_ms();
    while (now_ms() - start < ms) {
        const double t = now_ms();
        each();
        c.slowestCallMs = std::max(c.slowestCallMs, now_ms() - t);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    c.seconds = (now_ms() - start) / 1000;
    c.all = fake.syncs - all;
    c.main = fake.mainSyncs - main;
    return c;
}
void wait_for(const std::function<bool()>& done, double ms) {
    for (const double start = now_ms(); !done() && now_ms() - start < ms;)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

bool gaze_synced_by_layer() {
    std::lock_guard guard(gaze.mutex);
    return gaze.layerSyncs > 0;
}
GazeSync::Mode mode_now() {
    std::lock_guard guard(gaze.mutex);
    return gaze.sync.mode();
}
bool last_sets_are(std::vector<XrActionSet> want) {
    std::lock_guard guard(fake.mutex);
    if (want.size() != fake.lastSets.size()) return false;
    for (size_t i = 0; i < want.size(); ++i)
        if (fake.lastSets[i].actionSet != want[i]) return false;
    return true;
}

// The verdict of a fresh runtime without its half a minute: twenty eye movements told to the rules on an earlier clock.
void told_fresh() {
    std::lock_guard guard(gaze.mutex);
    double t = now_ms() - 60'000;
    GazeLook a, b;
    a.ok = b.ok = true;
    b.dir[0] = std::sin(0.3);
    b.dir[2] = -std::cos(0.3);
    gaze.sync = GazeSync{};
    gaze.sync.synced(t, nullptr, a);
    for (int i = 0; i < 100 && gaze.sync.mode() == GazeSync::Mode::Testing; ++i) {
        t += 400;
        const GazeLook &from = i % 2 ? b : a, &to = i % 2 ? a : b;
        gaze.sync.synced(t, &from, from);
        gaze.sync.synced(t + 5, &to, to);  // the eyes there within one lookup
        gaze.sync.synced(t + 100, &to, to);
    }
}

void query_and_fresh_runtime() {
    start_session(false, true);
    XrVector3f d{};
    const int before = fake.syncs;
    const XrResult first = query();
    check(first == XR_SUCCESS && fake.syncs == before + 1 && last_sets_are({querySet, querySet, gaze.set}),
          "OpenComposite's first query reaches the runtime, with the layer's set");
    locate(d);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    bool answered = true;
    const Counts testing = frames(500, [&] {
        answered &= query() == XR_SUCCESS && query() == XR_SUCCESS;
        locate(d);
    });
    std::printf("     not decided yet: %.0f syncs a second, %d on the game's thread\n", testing.all / testing.seconds,
                testing.main);
    check(answered && testing.main == 0 && testing.all > 10 && last_sets_are({querySet, querySet, gaze.set}),
          "its later queries get the last sync's result: the gaze thread syncs, with their sets");
    {
        std::lock_guard guard(gaze.mutex);
        check(gaze.appSyncs == 0 && gaze.querySyncs == 1 && gaze.queriesAnswered > 0,
              "the queries don't count as the game syncing its input");
    }
    // The verdict, from the fake eyes' own movements.
    const double start = now_ms();
    while (mode_now() == GazeSync::Mode::Testing && now_ms() - start < 40'000) {
        query();
        locate(d);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("     fresh runtime: decided after %.1f s\n", (now_ms() - start) / 1000 + 0.55);
    check(mode_now() == GazeSync::Mode::OnDemand, "a runtime with a fresh gaze is found out");
    int stale = 0, looks = 0;
    const Counts calm = frames(2500, [&] {
        answered &= query() == XR_SUCCESS && query() == XR_SUCCESS;
        const double want = eyes_now();
        if (locate(d) && std::fmod(now_ms(), kJumpMs) > 100) {
            ++looks;
            stale += d.x * want < 0;
        }
    });
    std::printf("     fresh runtime: %d syncs in %.1f s, %d on the game's thread; %d of %d gazes behind the eyes\n",
                calm.all, calm.seconds, calm.main, stale, looks);
    check(answered && calm.all >= 1 && calm.all <= 4 && calm.main == 0,
          "... then about a sync a second, none by the queries");
    check(looks > 30 && stale * 10 <= looks, "... and the gaze goes on following the eyes");
}

void queries_that_go_through() {
    start_session(false, true);
    XrVector3f d{};
    query();
    locate(d);
    wait_for([] { return gaze_synced_by_layer(); }, 2000);
    told_fresh();
    const auto reaches = [](const std::function<void()>& call) {
        const int before = fake.mainSyncs;
        call();
        return fake.mainSyncs == before + 1;
    };
    check(!reaches([] { query(); }), "a query with nothing new is answered (the precondition)");
    check(reaches([] { game_sync({{querySet, XR_NULL_PATH}}); }),
          "a query with other sets than the last reaches the runtime");
    const XrBaseInStructure extension{XR_TYPE_UNKNOWN};
    check(reaches([&] { game_sync({{querySet, XR_NULL_PATH}}, &extension); }),
          "... one with an extension's struct too");
    gaze_thread_stop();
    {
        std::lock_guard guard(gaze.mutex);
        gaze.layerSyncQpc = qpc_now() - qpc_ms(1600);
    }
    check(reaches([] { game_sync({{querySet, XR_NULL_PATH}}); }),
          "... and one while the layer hasn't synced for a while");
}

void latched_runtime() {
    start_session(true, true);
    XrVector3f d{};
    query();
    const double start = now_ms();
    while (mode_now() == GazeSync::Mode::Testing && now_ms() - start < 40'000) {
        query();
        locate(d);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("     latched runtime: decided after %.1f s\n", (now_ms() - start) / 1000);
    check(mode_now() == GazeSync::Mode::EveryLookup, "a runtime with the gaze of the last sync is found out");
    uint64_t lookups;
    {
        std::lock_guard guard(gaze.mutex);
        lookups = gaze.queries;
    }
    const Counts c = frames(700, [&] {
        query();
        locate(d);
    });
    std::lock_guard guard(gaze.mutex);
    lookups = gaze.queries - lookups;
    std::printf("     latched runtime: %d syncs for %llu lookups\n", c.all, static_cast<unsigned long long>(lookups));
    check(c.main == 0 && c.all > 20 && std::abs(c.all - static_cast<int>(lookups)) <= 2,
          "... a sync before every lookup, on the gaze thread");
}

// A game that reads controllers: each of its syncs reaches the runtime on its own thread, and the layer makes none.
void game_with_input() {
    start_session(false, true);
    XrVector3f d{};
    const std::vector<XrActiveActionSet> input = {{inputSet, kLeft}, {inputSet, kRight}};
    int calls = 0;
    const Counts c = frames(600, [&] {
        game_sync(input);
        ++calls;
        locate(d);
    });
    check(c.main == calls && c.all == calls && last_sets_are({inputSet, inputSet, gaze.set}),
          "a game with input of its own: every sync of its reaches the runtime, the layer adds none");
    int queries = 0;
    const Counts mixed = frames(200, [&] {
        game_sync(input);
        query();
        queries += 2;
        locate(d);
    });
    check(mixed.main == queries && mixed.all == queries, "... a query among them reaches it too");
    fake.focused = false;
    check(game_sync(input) == XR_SESSION_NOT_FOCUSED, "... and it gets the runtime's own result");
    fake.focused = true;
    game_sync(input);
    told_fresh();
    const int before = fake.syncs;
    const double paused = now_ms();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const int during = fake.syncs;
    check(during == before || now_ms() - paused > 240, "the game pausing for less than 250 ms: no sync by the layer");
    wait_for([&] { return fake.syncs > before; }, 3000);
    const Counts lapsed = frames(1500, [&] { locate(d); });
    check(fake.syncs > before && last_sets_are({inputSet, inputSet, gaze.set}) && lapsed.all <= 3 && lapsed.main == 0,
          "it stops: the layer syncs its sets, about once a second with a fresh gaze");
}

void settings_menu() {
    start_session(false, true);
    XrVector3f d{};
    query();
    locate(d);
    wait_for([] { return gaze_synced_by_layer(); }, 2000);
    told_fresh();
    const auto frame = [&] {
        query();
        locate(d);
        menu_tick();
    };
    frames(200, frame);
    const Counts off = frames(1500, frame);
    fake.controllerOn = true;
    wait_for(
        [&] {
            frame();
            return fake.latchedController.load();
        },
        3000);
    frames(100, frame);
    const Counts on = frames(1000, frame);
    std::printf("     menu: %.1f syncs a second with no controller, %.1f with one on (%d on the game's thread)\n",
                off.all / off.seconds, on.all / on.seconds, off.main + on.main);
    check(off.all <= 3 && off.main == 0, "no controller on: the menu brings no syncs");
    check(on.all / on.seconds > 8 && on.all / on.seconds < 60 && on.main == 0,
          "a controller on: the gaze thread syncs for the menu, far less than at every lookup");
    double slowest = 0;
    bool opened = true;
    for (int i = 0; i < 6; ++i) {
        const bool was = menu.visible;
        fake.pressed = true;
        const double t = now_ms();
        wait_for(
            [&] {
                frame();
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                return menu.visible != was;
            },
            3000);
        slowest = std::max(slowest, now_ms() - t);
        opened &= menu.visible != was;
        fake.pressed = false;
        frames(100, frame);
    }
    std::printf("     menu: a press shows within %.0f ms\n", slowest);
    check(opened && slowest < 400, "a press opens and closes the menu long before the next sync of the gaze would");
    // No gaze lookups (Foveation fixed, the thread never started): the menu syncs by itself.
    start_session(false, true);
    fake.controllerOn = true;
    query();
    const Counts alone = frames(500, [&] {
        query();
        menu_tick();
    });
    check(alone.main / alone.seconds > 5 && alone.main / alone.seconds < 45 && alone.all == alone.main,
          "no gaze lookups: the menu syncs itself, at most every 25 ms, and the queries get that result");
}

void focus_loss() {
    start_session(false, true);
    XrVector3f d{};
    query();
    locate(d);
    wait_for([] { return gaze_synced_by_layer(); }, 2000);
    told_fresh();
    frames(300, [&] { locate(d); });
    int before = fake.syncs;
    double t = now_ms();
    session_state(XR_SESSION_STATE_VISIBLE);
    wait_for([&] { return fake.syncs > before; }, 3000);
    const double lost = now_ms() - t;
    check(query() == XR_SESSION_NOT_FOCUSED, "focus lost: the query is told so");
    const Counts out = frames(1000, [&] { locate(d); });
    before = fake.syncs;
    t = now_ms();
    session_state(XR_SESSION_STATE_FOCUSED);
    wait_for([&] { return fake.syncs > before; }, 3000);
    const double regained = now_ms() - t;
    std::printf("     focus: synced %.0f ms after losing it, %.0f ms after getting it back, %.1f a second without\n",
                lost, regained, out.all / out.seconds);
    check(lost < 400 && regained < 400, "a change of the session's state is synced at once");
    check(out.all >= 4 && out.all <= 12, "... and without a tracked gaze about every 100 ms");
    check(query() == XR_SUCCESS, "focus back: the query is told so");
}

void destroyed_set() {
    start_session(false, true);
    XrVector3f d{};
    query();
    locate(d);
    wait_for([] { return gaze_synced_by_layer(); }, 2000);
    fake.syncMs = 20;  // so that the destruction lands in a sync
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    layerDestroyActionSet(querySet);
    const int before = fake.syncs;
    wait_for([&] { return fake.syncs >= before + 3; }, 3000);
    check(fake.destroyedSynced == 0 && last_sets_are({gaze.set}), "a destroyed set is synced no more");
    const XrActionSet old = querySet;
    querySet = make_set("opencomposite-internal-info-set");
    const int main = fake.mainSyncs;
    query();
    check(old != querySet && fake.mainSyncs == main + 1, "a new query set: its first query reaches the runtime");
    gaze_thread_stop();
    check(fake.inSync == 0, "the gaze thread stops with its sync finished");
}

// A runtime whose xrSyncActions takes long: only the gaze thread waits for it.
void slow_syncs() {
    start_session(true, true);
    XrVector3f d{};
    query();
    locate(d);
    wait_for([] { return gaze_synced_by_layer(); }, 2000);
    fake.syncMs = 200;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const Counts c = frames(1500, [&] {
        query();
        locate(d);
        menu_tick();
    });
    std::printf("     syncs of 200 ms: %d on the gaze thread, the game's frame calls took %.1f ms at most\n",
                c.all - c.main, c.slowestCallMs);
    check(c.main == 0 && c.all > 3 && c.slowestCallMs < 120,
          "gaze_now, the query and the menu never wait for a sync on the gaze thread");
}

void without_the_thread() {
    start_session(false, false);
    XrVector3f d{};
    query();
    locate(d);
    told_fresh();
    const Counts fresh = frames(1500, [&] {
        query();
        locate(d);
    });
    check(!gazeThread.thread.joinable() && fresh.all >= 1 && fresh.all <= 3,
          "gaze_thread=0, a fresh gaze: about a sync a second");
    start_session(true, false);
    query();
    locate(d);
    int calls = 0, behind = 0;
    const Counts latched = frames(500, [&] {
        query();
        const double want = eyes_now();
        locate(d);
        behind += d.x * want < 0;
        ++calls;
    });
    check(latched.all == calls && behind <= 3, "gaze_thread=0, a latched gaze: a sync before every lookup");
}

void refused_sets() {
    start_session(false, false);
    XrVector3f d{};
    fake.refusesGameSets = true;
    const int before = fake.syncs;
    check(game_sync({{inputSet, XR_NULL_PATH}}) == XR_SUCCESS && fake.syncs == before + 2 && last_sets_are({inputSet}),
          "the game's sync refused with the layer's set: made without it");
    {
        std::lock_guard guard(gaze.mutex);
        gaze.appSyncQpc = qpc_now() - qpc_ms(1000);
    }
    locate(d);
    check(last_sets_are({gaze.set}), "the layer's sync refused with the game's sets: its own alone");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    mainThread = std::this_thread::get_id();
    timeBeginPeriod(1);  // as a game has it: the gaze thread wakes every 4 to 5 ms, not every 16
    const std::wstring logPath = temp_path(L"simqvfr-gaze-layer-sync-test.log");
    DeleteFileW(logPath.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", logPath.c_str());
    games::IdentityAdapter openCompositeGame(&ac::kGame);
    game = &openCompositeGame;
    experiment.views4 = experiment.views4Compose = experiment.gaze = true;
    experiment.gazePollHz = 250;
    experiment.gazeFreezeMs = 0;  // no gaze filter: it holds a jump of 20 degrees back until it is confirmed
    experiment.gazeJumpDeg = 0;
    live.ini = temp_path(L"gaze_layer_sync_test.ini");
    install_runtime();
    query_and_fresh_runtime();
    queries_that_go_through();
    latched_runtime();
    game_with_input();
    settings_menu();
    focus_loss();
    destroyed_set();
    slow_syncs();
    without_the_thread();
    refused_sets();
    gaze_sync_report(1);
    gaze_thread_stop();
    check(fake.overlaps == 0, "no two syncs in the runtime at once, in all of the above");
    timeEndPeriod(1);
    const std::string log = read_text(logPath);
    const auto count = [&](const char* text) {
        int n = 0;
        for (size_t at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) ++n;
        return n;
    };
    for (size_t at = log.find("gaze sync:"); at != std::string::npos; at = log.find("gaze sync:", at + 1))
        std::printf("     %s\n", log.substr(at, log.find_first_of("\r\n", at) - at).c_str());
    check(count("gaze is fresh without xrSyncActions") == 1 && count("gaze is the one of the last xrSyncActions") == 1,
          "the log: one line for each verdict");
    check(count("gaze sync: xrSyncActions by the layer on the game's threads") == 1, "the log: the report's line");
    return test_result();
}
