// Focus textures made, kept or let go at a frame's start.
#include "engine/multiview/focus_frame.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"
#include "engine/focus_hold_logic.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/start.h"
#include "engine/multiview/focus_cap.h"
#include "games/game_notice.h"
#include "lang.h"

namespace simqvfr::mv12 {

// ---- focus textures: made, kept or let go at a frame's start (frame()'s thread alone) ----

std::atomic<uint32_t> compFailNext{0};    // (the tests) the next creations fail as a full heap answers
std::atomic<uint64_t> compSettleMs{500};  // a new size held this long before a set is made for it
uint64_t compEpochNext = 0;
uint64_t compRoomsGen = 0;
uint64_t compLastFresh = 0;  // (comp_make) the bytes its last attempt asked for, beside what it kept
uint64_t compFailUsage = 0;  // the process's usage when a creation failed (a retry once it dropped by compLastFresh)
uint32_t compRoomsLive = 0;
bool compMsaaSaid = false;
// [experiment] ace_multiview_focus_textures_msaa (live, on unless 0): multisampled rooms' focus textures made at their
// sample count; 0 keeps the focus views in slice 1 at its capped size under MSAA, as before. (recon: ace/multiview-msaa)
std::atomic<bool> compMsaaOn{true};
uint32_t compAtlasSamples = 1;  // the eye atlas's rooms' most samples, for comp_say's line
uint32_t compNowSamples = 0;    // the eye atlas's most samples when the set in use was made (0: none in use)
bool compFreedWatching = false;
DropFirst compDropFirst;
std::weak_ptr<const CompSet> compDropWatch;  // the set let go first, until nothing holds it
std::atomic<bool> compDropHold{false};
std::atomic<int> compDropShortForTests{0};
std::atomic<bool> compDropHoldOffForTests{false};
constexpr uint64_t kCompHeldFrames = 64;
void comp_watch_retired(const std::shared_ptr<const CompSet>& old) {
    const uint64_t now = frames.load(std::memory_order_relaxed);
    if (old && old != compNow) compRetired.push_back({old, now, old->epoch, old->bytes, old->focusW, old->focusH});
    for (auto it = compRetired.begin(); it != compRetired.end();) {
        if (!it->set.expired() && now < it->at + kCompHeldFrames) {
            ++it;
            continue;
        }
        if (const std::shared_ptr<const CompSet> set = it->set.lock()) {
            const uint32_t n = set->lists.load(std::memory_order_relaxed);
            if (n && say(kSayCompHeld, 16))
                logf(
                    "d3d12 multiview: focus textures: set %llu (%ux%u a view, %.0f MB) replaced %llu frames ago is "
                    "still held by %u list(s) closed and not submitted: its textures stay until they are submitted or "
                    "reset",
                    static_cast<unsigned long long>(it->epoch), it->w, it->h,
                    static_cast<double>(it->bytes) / (1024.0 * 1024.0), static_cast<unsigned long long>(now - it->at),
                    n);
        }
        it = compRetired.erase(it);
    }
}
// The decision line: on (a set made: its size, rooms, bytes, the guard) or off, and why.
void comp_say(bool on, const char* why, const Geometry& g, uint32_t aW, uint32_t aH, const CompSet* set, bool past,
              uint32_t atlasRooms) {
    auto mb = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    logf(
        "d3d12 multiview: focus textures: %s: %s (asked %ux%u per view, eye %ux%u, %u rooms, %.0f MB, past the guard "
        "%s; %u sample(s))",
        on ? "on" : "off", why, aW, aH, g.eyeW, g.eyeH, set ? static_cast<uint32_t>(set->rooms.size()) : atlasRooms,
        set ? mb(set->bytes) : 0.0, past ? "yes" : "no", compAtlasSamples);
}
void comp_drop() {
    compNow.reset();
    compPlan.dropped();
    compBytesLive.store(0, std::memory_order_relaxed);
}
// A set for every room of the atlas, w x h a focus view (the textures a live set has at that size kept): all made or
// none (`why` then). past: made past the memory guard.
std::shared_ptr<CompSet> comp_make(const Geometry& g, uint32_t w, uint32_t h, bool& past, const char*& why,
                                   HRESULT& hr) {
    past = false;
    hr = S_OK;
    compMakes.fetch_add(1, std::memory_order_relaxed);
    auto set = std::make_shared<CompSet>();
    set->focusW = w;
    set->focusH = h;
    std::vector<std::pair<ID3D12Resource*, Room>> atlas;
    AcquireSRWLockShared(&roomLock);
    for (const auto& [r, room] : rooms)
        if (room.width == 2ull * g.eyeW && room.height == g.eyeH) atlas.emplace_back(r, room);
    ReleaseSRWLockShared(&roomLock);
    uint64_t fresh = 0;
    std::vector<std::pair<std::shared_ptr<Companion>, D3D12_RESOURCE_DESC>> toMake;
    for (const auto& [r, room] : atlas) {
        if (compNow)
            if (const auto it = compNow->rooms.find(r);
                it != compNow->rooms.end() && it->second->roomGen == room.generation && it->second->w == 2 * w &&
                it->second->h == h && it->second->samples == std::max(1u, room.samples)) {
                set->rooms[r] = it->second;
                set->bytes += it->second->bytes;
                continue;
            }
        // (from the room's record, copied under roomLock: never the game's resource, which another thread may be
        // releasing now)
        // (a multisampled room's at its sample count: one mip, no UAV, as the room; recon: ace/multiview-msaa)
        const uint32_t samples = std::max(1u, room.samples);
        const D3D12_RESOURCE_DESC d{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            0,
            2ull * w,
            h,
            1,
            1,
            room.format,
            {samples, 0},
            D3D12_TEXTURE_LAYOUT_UNKNOWN,
            samples > 1 ? room.flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : room.flags};
        auto c = std::make_shared<Companion>();
        c->hasClear = room.hasClear;
        c->clear = room.clear;
        c->room = r;
        c->roomGen = room.generation;
        c->w = 2 * w;
        c->h = h;
        c->samples = samples;
        c->depth = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        c->bytes = alloc_bytes(device.Get(), d);
        fresh += c->bytes;
        set->bytes += c->bytes;
        toMake.emplace_back(std::move(c), d);
    }
    compLastFresh = fresh;
    if (set->rooms.empty() && toMake.empty()) return why = "no room of the eye atlas yet", nullptr;
    // (past the guard only with something new to make: a set of kept textures adds nothing)
    if (const uint32_t pct = opts.vramGuardPercent; pct && (fresh || comp_old(kCompOldPast))) {
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        if (memory_info(device.Get(), m) && m.Budget && m.CurrentUsage + fresh > vram_guard_bytes(m.Budget, pct))
            past = true;
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    Own own;
    for (auto& [c, d] : toMake) {
        uint32_t fail = compFailNext.load();
        while (fail && !compFailNext.compare_exchange_weak(fail, fail - 1)) {
        }
        hr = fail ? E_OUTOFMEMORY
                  : device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kCompRest,
                                                    c->hasClear ? &c->clear : nullptr, IID_PPV_ARGS(&c->tex));
        D3D12_DESCRIPTOR_HEAP_DESC hd{c->depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                                      kCompViews};
        if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&c->heap));
        if (FAILED(hr)) return why = "a texture or its views not made", nullptr;  // (the made ones go with `set`)
        c->step = device->GetDescriptorHandleIncrementSize(hd.Type);
        set->rooms[c->room] = c;
    }
    return set;  // (its epoch given by comp_frame when it takes it in place of the one in use)
}
// The set just made holds exactly the textures of the one in use (every one reused, no room added or removed).
bool comp_same(const CompSet& a, const CompSet* b) {
    if (!b || a.focusW != b->focusW || a.focusH != b->focusH || a.outW != b->outW || a.outH != b->outH ||
        a.rooms.size() != b->rooms.size())
        return false;
    for (const auto& [r, c] : a.rooms)
        if (const auto it = b->rooms.find(r); it == b->rooms.end() || it->second != c) return false;
    return true;
}
// Each frame, before its constants: whether the focus views go to focus textures this frame, and at which size. `g`
// is changed to the size drawn there (not capped) while a set is in use.
const char* compRefused = nullptr;            // the refusal in force (comp_frame's), null: none
// Live eyes: a live region asks for the focus textures even when the focus fits slice 1 (live_frame sets it); why
// comp_frame couldn't give them (null: given or coming).
bool liveWantsSet = false;
const char* liveSetWhy = nullptr;
std::atomic<uint64_t> liveAtlasSig{0};
std::atomic<bool> liveAtlasMsaa{false};
std::atomic<bool> compTooSmallOld{false}, liveOrderOld{false};  // (the tests' controls: the order and need before)
uint32_t compRefusedW = 0, compRefusedH = 0;  // the refused set's focus size
bool compRefusedSaid = false;
uint32_t compNoHand = 0;                      // frames the upscaler took focus inputs from a set and handed none back
constexpr uint32_t kCompNoHandFrames = 30;
// A set's wait for its first hand-back, from the first frame the upscaler or focus AA took inputs from it (kept across
// a set made again at the same size for a room).
HandWait compWait;
// The mod's upscaler said it knowingly waits (focus_upscale_wait): the frame and why (0: never).
std::atomic<uint64_t> compModWaitFrame{0};
std::atomic<int> compModWaitWhy{0};
std::atomic<bool> compModWaitOffForTests{false};  // (the tests' control: the mod's waits not allowed for)
void focus_upscale_wait(int eye, int why) {
    if (eye < 0 || eye > 1 || why < 1 || why > 4) return;
    compModWaitWhy.store(why, std::memory_order_relaxed);
    compModWaitFrame.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // (+1: 0 never)
}
// Focus quality ([experiment] ace_multiview_focus_upscale, live, on unless 0): the share of the focus size drawn, from
// the mod's render scale; 1 (DLAA) with the key off.
std::atomic<bool> focusUpscaleKey{true}, focusJitterKey{true}, focusMipKey{true};
std::atomic<const char*> upGateWhy{nullptr};  // what keeps the share at 1 (upscale_gate), null when it doesn't
// Focus quality as this frame decided it (focus_upscale_state: the headset menu reads it from another thread).
std::atomic<bool> upStateSeen{false};
std::atomic<float> upStateAsked{1.0f};
std::atomic<uint32_t> upStateDrawn{0}, upStateOut{0};  // (width << 16 | height)
std::atomic<uint32_t> upStateAskedSize{0};             // (width << 16 | height; 0: not capped)
std::atomic<bool> upStateMsaa{false};
std::atomic<bool> upGateOpenForTests{false};  // (the tests: sizes checked without focus AA)
std::atomic<bool> upMsaaCheckOffForTests{false};  // (the tests' control: multisampled rooms not looked for)
// Once a second while anything happened below DLAA (the game list's holds and skips alone included): views upscaled,
// images published, held by why, the longest gap between published images.
UpSecond up_second_take() {
    static uint64_t lastViews = 0, lastPub = 0, lastGame = 0, lastSkip = 0, lastHeld[kUpHolds] = {};
    UpSecond d;
    static uint64_t lastCurrent = 0;
    const uint64_t v = count(kFocusUpscaled), p = upPublished.load(), gm = upHeldGame.load(),
                   sk = upFinalSkipped.load(), cur = upCurrent.load();
    d.views = v - lastViews, d.published = p - lastPub, d.gameHeld = gm - lastGame, d.skipped = sk - lastSkip;
    d.current = cur - lastCurrent;
    lastViews = v, lastPub = p, lastGame = gm, lastSkip = sk, lastCurrent = cur;
    for (int i = 0; i < kUpHolds; ++i) {
        const uint64_t h = upHeld[i].load();
        d.held[i] = h - lastHeld[i];
        lastHeld[i] = h;
    }
    d.longestMs = upLongestMs.exchange(0, std::memory_order_relaxed);
    bool held = false;
    for (const uint64_t h : d.held) held = held || h;
    const uint64_t lastPubMs = upLastPubMs.load(std::memory_order_relaxed), now = GetTickCount64();
    if ((held || d.gameHeld) && lastPubMs && now > lastPubMs) d.longestMs = std::max(d.longestMs, now - lastPubMs);
    return d;
}
void up_second_log() {
    const UpSecond d = up_second_take();
    if (!up_second_speaks(d)) return;
    const auto u = [](uint64_t x) { return static_cast<unsigned long long>(x); };
    logf(
        "d3d12 multiview: focus upscale: last second %llu focus view(s) upscaled, %llu image(s) published from our "
        "deferred list (%llu of them the current frame's own views, an eye not upscaled); the game list's final pass "
        "%llu held, %llu not drawn again (below DLAA only our deferred list publishes); images held: %s (the last "
        "image kept at most 3 lists while an eye isn't upscaled, then the current frame's own views); longest gap "
        "between published images %llu ms",
        u(d.views), u(d.published), u(d.current), u(d.gameHeld), u(d.skipped), up_second_held(d).c_str(),
        u(d.longestMs));
}
// The game draws its focus views now: a scene copy or a focus input taken within the last few frames (none ever seen:
// as before, drawing). In a pause or a loading screen neither comes.
std::atomic<bool> upIdleRuleOffForTests{false};  // (the tests' control: every frame counted as drawn)
bool game_draws_focus() {
    if (upIdleRuleOffForTests.load(std::memory_order_relaxed)) return true;
    const uint64_t now = frames.load(std::memory_order_relaxed),
                   scene = post.sceneFrame.load(std::memory_order_relaxed),
                   sourced = compSourcedFrame.load(std::memory_order_relaxed);
    return (!scene && !sourced) || now <= scene + 3 || now <= sourced + 3;
}
std::atomic<uint64_t> upGateRuns{0};  // (the tests: the gate's runs)
bool up_gate_now(bool asked) {
    if (upGateOpenForTests.load(std::memory_order_relaxed)) return true;
    upGateRuns.fetch_add(1, std::memory_order_relaxed);
    const uint64_t ranMs[2] = {aaRanMs[0].load(std::memory_order_relaxed), aaRanMs[1].load(std::memory_order_relaxed)},
                   ranFrame[2] = {aaRanFrame[0].load(std::memory_order_relaxed),
                                  aaRanFrame[1].load(std::memory_order_relaxed)};
    const char* why = nullptr;
    const bool was = upGate.on;
    const bool drawing = game_draws_focus(), wasIdle = upGate.idle;
    const bool on = upscale_gate(upGate, GetTickCount64(), frames.load(std::memory_order_relaxed) + 1, ranMs, ranFrame,
                                 why, UpscaleGateRules{}, asked, drawing);
    if (upGate.idle != wasIdle)
        logf("d3d12 multiview: focus upscale: gate: the game %s (%s): %s",
             drawing ? "draws its focus views again" : "draws no focus views", upGate.on ? "below DLAA" : "DLAA",
             drawing ? "focus AA has a second to run again before the gate drops"
                     : "the gate stays as it is; no drop counted, no backoff");
    const char* before = upGateWhy.exchange(why, std::memory_order_relaxed);
    upGateHold.store(static_cast<uint8_t>(upGate.hold), std::memory_order_relaxed);
    if (on != was || (!on && before != why)) {
        const UpscaleGateRules rules;
        if (on)
            logf(
                "d3d12 multiview: focus upscale: gate: below DLAA: both eyes' focus AA runs (step %u below DLAA this "
                "session, cap %u a minute and %u a session; %u drop(s) since the last clean minute)",
                upGate.downs, rules.perMinute, rules.perSession, upGate.drops);
        else
            logf("d3d12 multiview: focus upscale: gate: DLAA: %s", why);
    }
    return on;
}
std::atomic<bool> upStaleGateForTests{false};  // (the tests' control: the gate not run while DLAA is asked)
float comp_share(const Geometry& g) {
    const float asked = render_scale(g.renderScale);
    const bool key = focusUpscaleKey.load(std::memory_order_relaxed), below = key && asked < 1.0f;
    // (each frame, DLAA too: the gate watches the eyes and is never stale when a lower mode comes back; with the key
    // off focus quality never runs below DLAA: no gate, none of its lines)
    const bool open =
        key && (below || !upStaleGateForTests.load(std::memory_order_relaxed)) ? up_gate_now(below) : false;
    return below && !open ? 1.0f : key ? asked : 1.0f;
}
// The output size published with the frame: the set's (drawn below DLAA at focusW/H, its output outW/H), else what is
// drawn, at a share of 1. The share in force set to what is drawn.
// `why`: what keeps a share below 1 from running (null: nothing). One line when the outcome changes.
// Focus quality off (DLAA): our output texture let go (lists recorded before may still read it: buried).
void up_release() {
    std::lock_guard<std::mutex> lock(post.sceneLock);
    if (!post.upTex) return;
    bury(std::move(post.upTex));
    post.upMade = {};
    const uint64_t was = post.upBytes.exchange(0, std::memory_order_relaxed);
    logf("d3d12 multiview: focus upscale: our output texture let go (%.1f MB): the focus views drawn at the full size",
         was / (1024.0 * 1024.0));
}
// What the gate's hold reads as in the headset menu.
UpscaleOff gate_off(UpGateHold h) {
    switch (h) {
        case UpGateHold::kNoFocusAa:
            return UpscaleOff::kNoFocusAa;
        case UpGateHold::kBackoff:
            return UpscaleOff::kBackoff;
        case UpGateHold::kCappedMinute:
        case UpGateHold::kCappedSession:
            return UpscaleOff::kCapped;
        default:
            return UpscaleOff::kSettling;
    }
}
namespace impl {
std::string utf8_of_wide(const std::wstring& w);  // (twins.cpp)
}
// The focus views drawn smaller than asked (focus_cap.h): the menu's state, a log line when it changes, and the session's
// one headset notice under the game's MSAA. `momentary`: its reason a moment (the textures not made yet, no device yet).
void focus_cap_frame(const Geometry& g, const char* why, bool msaa, bool momentary) {
    const auto pack = [](uint32_t w, uint32_t h) {
        return std::min<uint32_t>(w, 0xFFFF) << 16 | std::min<uint32_t>(h, 0xFFFF);
    };
    static FocusCapState state;
    const FocusCapStep step =
        focus_cap_step(state, g.capped, momentary, g.askedW, g.askedH, g.focusW, g.focusH, msaa, GetTickCount64());
    upStateAskedSize.store(step.capped ? pack(g.askedW, g.askedH) : 0, std::memory_order_relaxed);
    upStateMsaa.store(msaa, std::memory_order_relaxed);
    if (step.changed) {
        if (step.capped)
            logf(
                "d3d12 multiview: focus cap: on: asked %ux%u a view, drawn %ux%u (slice 1 holds at most the eye's "
                "%ux%u): %s",
                g.askedW, g.askedH, g.focusW, g.focusH, g.eyeW, g.eyeH, why ? why : "no focus textures");
        else
            logf("d3d12 multiview: focus cap: off: the focus views at the size asked, %ux%u a view (drawn %ux%u)",
                 g.askedW, g.askedH, g.focusW, g.focusH);
    }
    if (step.notice) {
        const std::wstring size = std::to_wstring(g.focusW) + L"x" + std::to_wstring(g.focusH);
        games::game_notice(impl::utf8_of_wide(lang::tr(kFocusCapNoticeTitle)).c_str(),
                           impl::utf8_of_wide(lang::trf(kFocusCapMsaaLine, {{L"size", size}})).c_str(), 8000);
        logf(
            "d3d12 multiview: focus cap: headset notice shown (the game's MSAA, asked %ux%u, drawn %ux%u): once a "
            "session",
            g.askedW, g.askedH, g.focusW, g.focusH);
    }
}
void comp_out_size(Geometry& g, const CompSet* set, const char* why, UpscaleOff off) {
    focus_cap_frame(g, why, off == UpscaleOff::kMsaa,
                    off == UpscaleOff::kTexturesNotMade || off == UpscaleOff::kNoDevice);
    // (`below`: the set in use draws below its output, the geometry follows it; `running`: and the gate is open. The gate
    // dropped with that set still in use until DLAA's is made: drawn below, never said to run below.)
    const bool below = set && (set->outW != set->focusW || set->outH != set->focusH);
    const char* gateWhy = upGateOpenForTests.load(std::memory_order_relaxed) ? nullptr : upGateWhy.load();
    const bool running = below && !gateWhy;
    const float asked = render_scale(g.renderScale);
    g.outW = below ? set->outW : g.focusW;
    g.outH = below ? set->outH : g.focusH;
    if (!below) g.renderScale = 1.0f;
    {  // (the menu's state: the first reason that holds, the way a player would fix it)
        const bool ownWhy = off == UpscaleOff::kTexturesOff || off == UpscaleOff::kNoDevice ||
                            off == UpscaleOff::kMsaa || off == UpscaleOff::kTexturesRefused ||
                            off == UpscaleOff::kTexturesFailed || off == UpscaleOff::kTooSmall;
        UpscaleOff now = running ? UpscaleOff::kNone : off;
        if (!running && !ownWhy && gateWhy)
            now = gate_off(static_cast<UpGateHold>(upGateHold.load(std::memory_order_relaxed)));
        else if (!running && now == UpscaleOff::kNone)
            now = UpscaleOff::kTexturesNotMade;
        if (!focusUpscaleKey.load(std::memory_order_relaxed) && asked < 1.0f) now = UpscaleOff::kKeyOff;
        if (!(asked < 1.0f)) now = UpscaleOff::kDlaaAsked;
        upStateAsked.store(asked, std::memory_order_relaxed);
        upStateOff.store(static_cast<uint8_t>(now), std::memory_order_relaxed);
        upStateDrawn.store(std::min<uint32_t>(g.focusW, 0xFFFF) << 16 | std::min<uint32_t>(g.focusH, 0xFFFF),
                           std::memory_order_relaxed);
        upStateOut.store(std::min<uint32_t>(g.outW, 0xFFFF) << 16 | std::min<uint32_t>(g.outH, 0xFFFF),
                         std::memory_order_relaxed);
        upStateSeen.store(true, std::memory_order_relaxed);
    }
    if (!why && !running) why = gateWhy;  // (the gate's, when it holds DLAA)
    if (!focusUpscaleKey.load(std::memory_order_relaxed) && asked < 1.0f) why = "ace_multiview_focus_upscale=0";
    if (!(asked < 1.0f)) why = "DLAA asked (a render scale of 1)";
    struct Said {
        bool below = false, running = false;
        uint32_t w = 0, h = 0, ow = 0, oh = 0;
        const char* why = nullptr;
        bool operator==(const Said&) const = default;
    };
    static Said last{false, false, 0, 0, 0, 0, "DLAA asked (a render scale of 1)"};
    const Said now{below, running, g.focusW, g.focusH, g.outW, g.outH, running ? nullptr : why};
    if (now == last) return;
    last = now;
    if (!below) up_release();
    if (running)
        logf("d3d12 multiview: focus upscale: on: drawn %ux%u -> %ux%u a view (%.0f%% asked, %.1f%% x %.1f%% drawn)",
             g.focusW, g.focusH, g.outW, g.outH, asked * 100.0, 100.0 * g.focusW / std::max<uint32_t>(1, g.outW),
             100.0 * g.focusH / std::max<uint32_t>(1, g.outH));
    else if (below)
        logf(
            "d3d12 multiview: focus upscale: off: %s (asked %.0f%%; the set in use still drawn %ux%u -> %ux%u, the "
            "last image held, until the full size's is made)",
            why ? why : "nothing upscales the focus views", asked * 100.0, g.focusW, g.focusH, g.outW, g.outH);
    else
        logf("d3d12 multiview: focus upscale: off: %s (asked %.0f%%; drawn at the full %ux%u a view)",
             why ? why : "nothing upscales the focus views", asked * 100.0, g.focusW, g.focusH);
}
// [experiment] ace_multiview_focus_hold_size (live, 1 by default): while a size that needs focus textures settles, the
// size drawn before kept (focus_hold_logic.h); 0: slice 1's capped size meanwhile, as before. In force only once the
// mod read the size to come this session (focus_size_next): a mod that never asks keeps the capped size, as before.
std::atomic<bool> focusHoldSize{true};
// The size the core draws once the change in progress settles (focus_size_next): w, h, ow, oh, and the answer (0
// settled, 1 pending, 2 held: nothing to make now, not settled); the last frame's slice-1 size (the hold's).
std::atomic<uint64_t> focusNextIn{0}, focusNextOut{0};
std::atomic<int> focusNextState{0};
std::atomic<bool> focusNextAsked{false}, focusSessionNew{false};
FocusDrawn focusLastSlice;
std::atomic<uint64_t> focusHeldFrames{0};
std::atomic<uint64_t> focusDrawnForTests{0};  // (the last frame's drawn size, capped, in focus textures)
void comp_frame(Geometry& g) {
    const bool sourced = compSourced.exchange(false, std::memory_order_relaxed),
               handed = compHanded.exchange(false, std::memory_order_relaxed);
    if (compOldHand.load(std::memory_order_relaxed)) {  // (the control: any frame without inputs starts it over)
        compNoHand = compNow && sourced && !handed ? compNoHand + 1 : 0;
        compNoHandNow.store(compNoHand, std::memory_order_relaxed);
        if (compNoHand >= kCompNoHandFrames)
            comp_refuse("the upscaler took its focus inputs from the focus textures and handed none back for 30 frames",
                        compNow.get());
    } else {
        compNoHandNow.store(0, std::memory_order_relaxed);
        if (!compNow || comp_set_handed(*compNow)) {
            if (compWait.allowed && compWait.started)  // (one line per set the mod's waits were allowed for)
                logf(
                    "d3d12 multiview: focus textures: set %ux%u handed back %llu ms after its first use; %llu ms of it "
                    "allowed for the mod's waits (last: %s)",
                    compWait.w, compWait.h, static_cast<unsigned long long>(GetTickCount64() - compWait.firstMs),
                    static_cast<unsigned long long>(compWait.allowedMs), hand_wait_name(compWait.allowed));
            compWait = {};
        } else {
            if (compWait.w != compNow->focusW || compWait.h != compNow->focusH) compWait = {};
            compWait.w = compNow->focusW, compWait.h = compNow->focusH;
            const uint64_t f = frames.load(std::memory_order_relaxed), t = GetTickCount64();
            const uint64_t waitAt = compModWaitFrame.load(std::memory_order_relaxed);
            const int modWaits =
                !compModWaitOffForTests.load(std::memory_order_relaxed) && waitAt && f + 1 <= waitAt + 2
                    ? compModWaitWhy.load(std::memory_order_relaxed)
                    : 0;
            const HandVerdict v = compWait.step(sourced, modWaits, f, t, compNoHandMs.load(std::memory_order_relaxed));
            if (v != HandVerdict::kKeep) {
                logf(
                    "d3d12 multiview: focus textures: set %ux%u refused: no hand-back %llu ms (%llu frames) after its "
                    "first use, %s; %llu ms allowed for the mod's waits (last: %s)",
                    compWait.w, compWait.h, static_cast<unsigned long long>(t - compWait.firstMs),
                    static_cast<unsigned long long>(f - compWait.firstFrame),
                    v == HandVerdict::kRefuseBound ? "the bound (10 s) though the mod still waits"
                                                   : "30 frames and 1 s after one could be expected",
                    static_cast<unsigned long long>(compWait.allowedMs), hand_wait_name(compWait.allowed));
                comp_refuse(v == HandVerdict::kRefuseBound
                                ? "the mod's upscaler said it waits but handed nothing back into the focus textures "
                                  "in 10 s from their first use"
                                : "the upscaler or focus AA took focus inputs from the focus textures and handed none "
                                  "back into them in 30 frames and 1 s from when one could be expected",
                            compNow.get());
            }
        }
    }
    CompRefusal pending;
    {
        std::lock_guard<std::mutex> lock(compRefuseLock);
        pending = std::exchange(compRefusal, CompRefusal{});
    }
    if (pending.why) {  // (a set no longer in use: its refusal says nothing about the one in use now)
        const uint64_t nowEpoch = compNow ? compNow->epoch : 0;
        if (pending.epoch == nowEpoch || compRefuseAnyEpoch.load(std::memory_order_relaxed)) {
            if (!compRefused) {
                compRefused = pending.why;
                compRefusedW = compNow ? compNow->focusW : pending.w,
                compRefusedH = compNow ? compNow->focusH : pending.h;
            }
        } else if (say(kSayCompRefuse, 4)) {
            logf(
                "d3d12 multiview: focus textures: a refusal by a list of set %llu (%ux%u) ignored: set %llu in use now "
                "(%s)",
                static_cast<unsigned long long>(pending.epoch), pending.w, pending.h,
                static_cast<unsigned long long>(nowEpoch), pending.why);
        }
    }
    if (focusSessionNew.exchange(false, std::memory_order_relaxed)) focusLastSlice = {};  // (a new session's)
    if (!opts.focusTextures || !device) focusNextState.store(0, std::memory_order_relaxed), focusLastSlice = {};
    if (!opts.focusTextures) {
        compDropFirst.on = false;  // (a drop-first wait ends with them: nothing to make)
        compDropHold.store(false, std::memory_order_relaxed);
        compRefused = nullptr;
        compRefusedW = compRefusedH = 0;
        compRefusedSaid = false;
        if (compNow) {
            comp_say(false, "ace_multiview_focus_textures off", g, g.askedW, g.askedH, compNow.get(), false, 0);
            comp_drop();
        }
        return comp_out_size(g, nullptr, "focus textures off (ace_multiview_focus_textures=0)",
                             UpscaleOff::kTexturesOff);
    }
    if (!device) return comp_out_size(g, nullptr, "no device yet", UpscaleOff::kNoDevice);
    const uint32_t aW = g.askedW ? g.askedW : g.focusW, aH = g.askedH ? g.askedH : g.focusH;
    uint32_t atlasRooms = 0;
    uint64_t atlasSig = 0;  // (the eye atlas's rooms, which ones: rooms of another size change nothing here)
    bool msaa = false;
    uint32_t atlasSamples = 1;
    AcquireSRWLockShared(&roomLock);
    for (const auto& [r, room] : rooms)
        if (room.width == 2ull * g.eyeW && room.height == g.eyeH) {
            ++atlasRooms, msaa = msaa || room.samples > 1;
            atlasSamples = std::max(atlasSamples, room.samples);
            uint64_t x = reinterpret_cast<uintptr_t>(r) ^ (room.generation * 0x9E3779B97F4A7C15ull);
            x = (x ^ (x >> 31)) * 0xBF58476D1CE4E5B9ull;  // (order-free: a sum of each room's mix)
            atlasSig += x ^ (x >> 29);
        }
    ReleaseSRWLockShared(&roomLock);
    liveAtlasSig.store(atlasSig, std::memory_order_relaxed);  // (a held pass tried again once the rooms change)
    liveAtlasMsaa.store(msaa, std::memory_order_relaxed);     // (slice-1 mode: not with MSAA rooms unless its switch)
    // (a live change of the game's sample count is a rooms change: the set made again at the new count; with video
    // memory short the old set let go first, as at a size change)
    if (compAtlasSamples != atlasSamples && msaa && compMsaaOn.load(std::memory_order_relaxed))
        logf(
            "d3d12 multiview: focus textures: the eye atlas's rooms at %u sample(s) (were %u): focus textures made at "
            "their sample count (ace_multiview_focus_textures_msaa=1)",
            atlasSamples, compAtlasSamples);
    compAtlasSamples = atlasSamples;
    // (below DLAA: always focus textures, drawn at the share of the output's size; their UV is 0..1, slice 1's not)
    float share = comp_share(g);
    // (the game's MSAA: the focus views take it too, no focus modes below DLAA: drawn at the full size; recon:
    // ace/multiview-msaa)
    const bool msaaShare = msaa && share < 1.0f && !upMsaaCheckOffForTests.load(std::memory_order_relaxed);
    if (msaaShare) share = 1.0f;
    bool need = focus_textures_needed(g.eyeW, g.eyeH, aW, aH) || share < 1.0f;
    const bool forLive = !need && liveWantsSet;  // (live eyes: the eyes' own call needs the focus views' apart)
    need = need || liveWantsSet;
    liveSetWhy = nullptr;
    uint32_t w = 0, h = 0, outW = 0, outH = 0;
    bool limited = false;
    const char* tooSmall = nullptr;  // (a share below 1 no mode can take: DLAA, the reason said)
    if (need) {
        focus_texture_size(aW, aH, outW, outH, limited);
        focus_drawn_size(outW, outH, share, w, h);
        tooSmall = focus_share_too_small(outW, outH, share);
        if (tooSmall) {  // (the share no mode takes: DLAA's size; still made when the live region wants a set)
            w = outW, h = outH;
            need = focus_textures_needed(g.eyeW, g.eyeH, aW, aH) || (liveWantsSet && !compTooSmallOld.load());
        }
    }
    if (upMsaaCheckOffForTests.load(std::memory_order_relaxed) || compMsaaOn.load(std::memory_order_relaxed))
        msaa = false;    // (multisampled rooms take focus textures of their sample count; held only by the off switch)
    if (need && msaa) {  // (MSAA rooms with the off switch: the focus views stay in slice 1 at its capped size)
        if (!compMsaaSaid || compNow) {
            compMsaaSaid = true;
            comp_say(false,
                     "multisampled rooms: the focus views stay in slice 1 at its capped size "
                     "(ace_multiview_focus_textures_msaa=0)",
                     g, aW, aH, compNow.get(), false, atlasRooms);
        }
        if (compNow) comp_drop();
        need = false;
        if (liveWantsSet) liveSetWhy = "multisampled rooms (ace_multiview_focus_textures_msaa=0)";
    } else if (!msaa) {
        compMsaaSaid = false;
    }
    bool refusedHere = false;                 // (the asked size refused: not settled, a change may still come)
    if (const char* refused = compRefused) {  // (all or nothing: one look for the whole frame's focus views)
        if (!need || w != compRefusedW || h != compRefusedH) {
            compRefused = nullptr;  // (another asked size: tried again)
            compRefusedW = compRefusedH = 0;
            compRefusedSaid = false;
        } else {
            if (!compRefusedSaid) {
                compRefusedSaid = true;
                char text[300];
                std::snprintf(text, sizeof(text),
                              "a reader can't take them (%s): every focus view drawn in slice 1 at its capped size "
                              "until the asked size changes",
                              refused);
                comp_say(false, text, g, aW, aH, compNow.get(), false, atlasRooms);
            }
            if (compNow) comp_drop();
            need = false, refusedHere = true;
            if (liveWantsSet) liveSetWhy = refused;
        }
    }
    if (forLive && need) {
        static bool liveSaid = false;
        if (!liveSaid) {
            liveSaid = true;
            logf(
                "d3d12 multiview: live eyes: focus textures asked for the live region though the focus (%ux%u) fits "
                "slice 1: the eyes need a call of their own for their constants",
                aW, aH);
        }
    }
    const bool oldRooms = comp_old(kCompOldCount);
    const uint64_t gen = oldRooms ? roomGeneration.load(std::memory_order_relaxed) : atlasSig;
    const uint32_t nLive = oldRooms ? roomsLive.load(std::memory_order_relaxed) : atlasRooms;
    const bool roomsChanged = (compNow || compPlan.failed) && (gen != compRoomsGen || nLive != compRoomsLive);
    // (another output size at the same drawn size, a rounding's: made again as a size change)
    const bool outChanged = need && compNow && compNow->focusW == w && compNow->focusH == h &&
                            (compNow->outW != outW || compNow->outH != outH);
    bool freed = false;  // (after a failure: the process's usage dropped by what the set needs)
    if (compPlan.failed && compFailUsage && compLastFresh) {
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        freed = memory_info(device.Get(), m) && m.CurrentUsage + compLastFresh <= compFailUsage;
    }
    if (compFreedWatching && compFreedWatch.expired()) {  // (its textures buried now: freed after the grave's frames)
        compFreedWatching = false;
        if (compPlan.failed) {
            compPlan.retryAt = frames.load() + kGraveFrames + 2;
            if (say(kSayCompFreed, 8))
                logf(
                    "d3d12 multiview: focus textures: the set let go for the failed %ux%u is held by nothing now: that "
                    "size asked again once its textures are freed (%llu frames)",
                    compPlan.failW, compPlan.failH, static_cast<unsigned long long>(kGraveFrames + 2));
        }
    }
    compPlan.settleMs = compSettleMs.load(std::memory_order_relaxed);
    // Video memory short (looked at when a set changes, and each frame a size to come is pending: focus_size_next):
    // DropFirst's rule, the tests' answer when they force one.
    DXGI_QUERY_VIDEO_MEMORY_INFO mem{};
    bool memAsked = false, memKnown = false;
    const auto memoryShort = [&](uint64_t newBytes) {
        if (const int forced = compDropShortForTests.load(std::memory_order_relaxed)) return forced == 1;
        if (!memAsked) memAsked = true, memKnown = memory_info(device.Get(), mem);
        return memKnown && drop_first_needed(mem.CurrentUsage, mem.Budget, newBytes);
    };
    const bool dropNow = compNow && !need && memoryShort(0);
    const uint64_t nowMs = GetTickCount64(), frameNow = frames.load();
    TexAction a = compPlan.step(need, w, h, nowMs, frameNow, roomsChanged || outChanged, freed, dropNow);
    bool dropMade = false;  // (this frame makes the set a drop-first change waited for)
    if (compDropFirst.on) {
        if (!need || w != compDropFirst.w || h != compDropFirst.h) {  // (another size asked: as before from here)
            logf(
                "d3d12 multiview: focus textures: memory short: the %ux%u set the old %ux%u one was let go for isn't "
                "asked any more (now %ux%u%s): the focus image no longer held (%llu frames, %llu ms)",
                compDropFirst.w, compDropFirst.h, compDropFirst.oldW, compDropFirst.oldH, need ? w : 0, need ? h : 0,
                need ? "" : ", slice 1", static_cast<unsigned long long>(frameNow - compDropFirst.startFrame),
                static_cast<unsigned long long>(nowMs - compDropFirst.startMs));
            compDropFirst.on = false;
            compDropHold.store(false, std::memory_order_relaxed);
        } else if (const DropStep st = compDropFirst.step(!compDropWatch.expired(), frameNow, nowMs, kGraveFrames);
                   st == DropStep::kWait) {
            a = TexAction::kKeep;  // (the old set's textures still on the GPU's hands: the image held)
        } else {
            a = TexAction::kMake, dropMade = true;
            if (st == DropStep::kTimeout)
                logf(
                    "d3d12 multiview: focus textures: memory short: the old %ux%u set still held after %llu frames, "
                    "%llu ms (the bound): the %ux%u one made now, as before (both may be alive a moment)",
                    compDropFirst.oldW, compDropFirst.oldH,
                    static_cast<unsigned long long>(frameNow - compDropFirst.startFrame),
                    static_cast<unsigned long long>(nowMs - compDropFirst.startMs), w, h);
        }
    }
    const bool samplesChanged = compNow && compNowSamples && compNowSamples != compAtlasSamples;
    if (a == TexAction::kMake && !dropMade && !compDropFirst.on && compNow &&
        (compNow->focusW != w || compNow->focusH != h || samplesChanged)) {
        // A size or sample-count change with video memory short: the old set let go first (both alive would pass the
        // budget; recon: ace/multiview-msaa).
        uint64_t newBytes = set_bytes_at(compNow->bytes, compNow->focusW, compNow->focusH, w, h);
        if (samplesChanged) newBytes = newBytes / compNowSamples * compAtlasSamples;
        if (memoryShort(newBytes)) {
            if (samplesChanged)
                logf(
                    "d3d12 multiview: focus textures: memory short at a sample-count change (%u -> %u sample(s)): the "
                    "set in use let go first (drop-first, as at a size change)",
                    compNowSamples, compAtlasSamples);
            // (forced by the tests: the figures said too)
            if (!memAsked) memAsked = true, memKnown = memory_info(device.Get(), mem);
            compDropFirst.start(compNow->focusW, compNow->focusH, w, h, compNow->bytes, memKnown ? mem.CurrentUsage : 0,
                                memKnown ? mem.Budget : 0, frameNow, nowMs);
            compDropWatch = compNow;
            comp_drop();
            compDropHold.store(true, std::memory_order_relaxed);
            logf(
                "d3d12 multiview: focus textures: memory short: set %ux%u (%.0f MB) let go before the %ux%u one (about "
                "%.0f MB) is made: the process uses %llu of %llu MB; the last focus image held until the GPU is done "
                "with the old set (at most %llu frames or %llu ms)",
                compDropFirst.oldW, compDropFirst.oldH, compDropFirst.oldBytes / (1024.0 * 1024.0), w, h,
                newBytes / (1024.0 * 1024.0), static_cast<unsigned long long>(compDropFirst.usageBefore >> 20),
                static_cast<unsigned long long>(compDropFirst.budget >> 20),
                static_cast<unsigned long long>(kDropFirstMaxFrames), static_cast<unsigned long long>(kDropFirstMaxMs));
            a = TexAction::kKeep;
        }
    }
    if (a == TexAction::kDrop) {
        comp_say(false,
                 dropNow ? "the asked size fits slice 1 again: drawn there, the focus textures let go at once (video "
                           "memory short: no settle)"
                         : "the asked size fits slice 1 again: drawn there, the focus textures let go",
                 g, aW, aH, compNow.get(), false, atlasRooms);
        comp_drop();
    } else if (a == TexAction::kMake) {
        bool past = false;
        const char* why = nullptr;
        HRESULT hr = S_OK;
        std::shared_ptr<CompSet> set = comp_make(g, w, h, past, why, hr);
        if (set) set->outW = outW, set->outH = outH;
        compRoomsGen = gen;
        compRoomsLive = nLive;
        if (!set) {
            // A smaller set in use is let go now (all or nothing: this frame draws slice 1 at its capped size, whole);
            // the new size asked again once after its textures are really freed (the grave's frames), then as below.
            const bool hadSet = compNow != nullptr;
            const bool first = compPlan.failed_at(w, h, GetTickCount64(), 0);
            compFreedWatch = compNow;  // (the retry's frame set once nothing holds it any more: comp_frame)
            compFreedWatching = hadSet;
            compNow.reset();
            compBytesLive.store(0, std::memory_order_relaxed);
            DXGI_QUERY_VIDEO_MEMORY_INFO m{};
            compFailUsage = memory_info(device.Get(), m) ? m.CurrentUsage : 0;
            if (hr != S_OK && first) bump(kFocusTexturesFailed);  // (the mod's notice: once per failed size)
            if (liveWantsSet) liveSetWhy = "their creation failed (the line below)";
            logf(
                "d3d12 multiview: focus textures: NOT made (%s, hr 0x%08lx) for %ux%u per view on %u rooms, %llu MB "
                "asked (failure %u at this size): the focus views drawn in slice 1 at its capped size%s; asked again "
                "%s",
                why, static_cast<unsigned long>(hr), w, h, atlasRooms,
                static_cast<unsigned long long>(compLastFresh >> 20), compPlan.failCount,
                hadSet ? " (the set in use let go: all or nothing)" : "",
                hadSet ? "once the set let go is freed (no list or work holds it, then the grave's frames), then at a "
                         "size or room change, when the usage drops by that much, or after 5 s, 15 s, then each 60 s"
                       : "at a size or room change, when the usage drops by that much, or after 5 s, 15 s, then each "
                         "60 s");
        } else if (!comp_old(kCompOldKeep) && comp_same(*set, compNow.get())) {
            compPlan.made(w, h);  // (nothing new: the set in use, its epoch, hold and slots kept)
            if (say(kSayCompKept, 64))
                logf(
                    "d3d12 multiview: focus textures: rooms checked again: every texture of set %llu reused, none "
                    "added or removed: the set kept (its epoch, hold and slots unchanged)",
                    static_cast<unsigned long long>(compNow->epoch));
        } else {
            const bool sizeChange = !compNow || compNow->focusW != w || compNow->focusH != h || outChanged;
            size_t kept = 0;  // (textures of the set in use taken over)
            for (const auto& [r, c] : set->rooms)
                if (compNow)
                    if (const auto it = compNow->rooms.find(r); it != compNow->rooms.end() && it->second == c) ++kept;
            set->epoch = ++compEpochNext;
            compNow = set;
            compNowSamples = compAtlasSamples;
            compPlan.made(w, h);
            compBytesLive.store(set->bytes, std::memory_order_relaxed);
            bump(kFocusTexturesMade);
            if (past) bump(kFocusTexturesPastGuard);
            char text[256];
            char roomsText[96];
            std::snprintf(roomsText, sizeof(roomsText), "rooms came or went: set %llu made again, %zu of %zu kept",
                          static_cast<unsigned long long>(set->epoch), kept, set->rooms.size());
            std::snprintf(text, sizeof(text), "%s: the focus views drawn %ux%u each in textures of their own%s",
                          sizeChange ? "the asked size doesn't fit slice 1" : roomsText, w, h,
                          limited ? " (scaled down whole to 8192 px a view, D3D12's 16384 for two side by side)" : "");
            comp_say(true, text, g, aW, aH, set.get(), past, atlasRooms);
        }
    }
    if (dropMade) {  // (the one line per drop-first change: sizes, memory before and after, the hold)
        DXGI_QUERY_VIDEO_MEMORY_INFO after{};
        const bool afterKnown = memory_info(device.Get(), after);
        const bool made = compNow && compNow->focusW == w && compNow->focusH == h;
        logf(
            "d3d12 multiview: focus textures: memory short: size change %ux%u -> %ux%u %s: the process used %llu MB "
            "before, %llu MB now (budget %llu MB); the focus image held %llu frames, %llu ms (the old set free after "
            "%llu frames, then %llu grave frames)",
            compDropFirst.oldW, compDropFirst.oldH, w, h,
            made ? "done, the new set made" : "NOT done: the new set not made (slice 1 at its capped size, as before)",
            static_cast<unsigned long long>(compDropFirst.usageBefore >> 20),
            static_cast<unsigned long long>(afterKnown ? after.CurrentUsage >> 20 : 0),
            static_cast<unsigned long long>((afterKnown ? after.Budget : compDropFirst.budget) >> 20),
            static_cast<unsigned long long>(frameNow - compDropFirst.startFrame),
            static_cast<unsigned long long>(nowMs - compDropFirst.startMs),
            static_cast<unsigned long long>(
                compDropFirst.freedFrame ? compDropFirst.freedFrame - compDropFirst.startFrame : 0),
            static_cast<unsigned long long>(kGraveFrames));
        compDropFirst.on = false;
        compDropHold.store(false, std::memory_order_relaxed);
    }
    {  // (the size the core draws once this settles, for the mod's upscaler to make ready: focus_size_next)
        const bool other = need && (!compNow || compNow->focusW != w || compNow->focusH != h || compNow->outW != outW ||
                                    compNow->outH != outH);
        int next = refusedHere ? 2 : 0;
        // (held, nothing made ahead: refused, failed and retried, or video memory short, the old set let go first:
        // the switch's own memory rule, so nothing is made beside both sets)
        if (other)
            next = compPlan.failed && compPlan.failW == w && compPlan.failH == h ? 2
                   : compDropFirst.on                                            ? 2
                   : memoryShort(compNow ? set_bytes_at(compNow->bytes, compNow->focusW, compNow->focusH, w, h) : 0)
                       ? 2
                       : 1;
        focusNextState.store(next, std::memory_order_relaxed);
        if (next == 1) {
            focusNextIn.store(uint64_t{w} << 32 | h, std::memory_order_relaxed);
            focusNextOut.store(uint64_t{outW} << 32 | outH, std::memory_order_relaxed);
        }
    }
    FocusHoldFacts hf;
    hf.key = focusHoldSize.load(std::memory_order_relaxed);
    hf.need = need, hf.haveSet = compNow != nullptr, hf.keep = a == TexAction::kKeep, hf.failed = compPlan.failed;
    hf.refused = compRefused != nullptr, hf.capped = g.capped, hf.eyeW = g.eyeW, hf.eyeH = g.eyeH;
    hf.box = g.box, hf.boxY = g.boxY;
    if (!focusNextAsked.load(std::memory_order_relaxed) && focus_hold_old(hf, focusLastSlice)) {
        static bool saidNotAsked = false;  // (once: the mod doesn't know about the size to come)
        if (!std::exchange(saidNotAsked, true))
            logf(
                "d3d12 multiview: focus textures: settling: hold size not in force: the mod hasn't read the size to "
                "come (focus_size_next) this session: slice 1's capped %ux%u meanwhile, as before",
                g.focusW, g.focusH);
        hf.key = false;
    }
    if (focus_hold_old(hf, focusLastSlice)) {
        static uint64_t saidFor = 0;  // (once a change: the asked size)
        if (const uint64_t key = uint64_t{w} << 32 | h; std::exchange(saidFor, key) != key)
            logf(
                "d3d12 multiview: focus textures: settling: the focus views kept at the %ux%u drawn before (not slice "
                "1's capped %ux%u) until their %ux%u textures are made, then that size at once "
                "(ace_multiview_focus_hold_size=1)",
                focusLastSlice.w, focusLastSlice.h, g.focusW, g.focusH, w, h);
        g.focusW = focusLastSlice.w, g.focusH = focusLastSlice.h, g.capped = false;
        focusHeldFrames.fetch_add(1, std::memory_order_relaxed);
    }
    // (a set in use: its size drawn, the slice-1 size before it no longer the one to keep)
    focusLastSlice = compNow ? FocusDrawn{} : FocusDrawn{true, g.focusW, g.focusH, g.eyeW, g.eyeH, g.box, g.boxY};
    if (compNow) {
        g.focusW = compNow->focusW;
        g.focusH = compNow->focusH;
        g.capped = false;
        g.companion = true;
    }
    focusDrawnForTests.store(uint64_t{g.focusW} << 34 | uint64_t{g.focusH} << 4 | (g.capped ? 2u : 0u) |
                                 (g.companion ? 1u : 0u),
                             std::memory_order_relaxed);
    comp_out_size(g, compNow.get(),
                  msaa               ? "multisampled rooms (the game's MSAA): ace_multiview_focus_textures_msaa=0"
                  : compRefused      ? "the focus textures refused (a reader can't take them)"
                  : tooSmall         ? tooSmall
                  : !compNow && need ? "the focus textures not made (yet)"
                  : msaaShare ? "multisampled rooms (the game's MSAA): its MSAA on the focus views, no focus modes"
                  : !compNow  ? "the focus textures not made (yet)"
                              : nullptr,
                  msaa               ? UpscaleOff::kMsaa
                  : compRefused      ? UpscaleOff::kTexturesRefused
                  : tooSmall         ? UpscaleOff::kTooSmall
                  : !compNow && need ? (compPlan.failed ? UpscaleOff::kTexturesFailed : UpscaleOff::kTexturesNotMade)
                  : msaaShare        ? UpscaleOff::kMsaa
                  : !compNow         ? (compPlan.failed ? UpscaleOff::kTexturesFailed : UpscaleOff::kTexturesNotMade)
                                     : UpscaleOff::kNone);
}

int focus_size_next(uint32_t& w, uint32_t& h, uint32_t& ow, uint32_t& oh) {
    if (!focusNextAsked.exchange(true, std::memory_order_relaxed))
        logf(
            "d3d12 multiview: focus textures: the mod reads the size to come (focus_size_next): the size before kept "
            "while a new one settles from here (ace_multiview_focus_hold_size=%d)",
            focusHoldSize.load(std::memory_order_relaxed) ? 1 : 0);
    const int state = focusNextState.load(std::memory_order_relaxed);
    const bool pending = state == 1;
    const uint64_t in = focusNextIn.load(std::memory_order_relaxed), out = focusNextOut.load(std::memory_order_relaxed);
    w = pending ? static_cast<uint32_t>(in >> 32) : 0, h = pending ? static_cast<uint32_t>(in) : 0;
    ow = pending ? static_cast<uint32_t>(out >> 32) : 0, oh = pending ? static_cast<uint32_t>(out) : 0;
    return state;
}
void focus_hold_session() {
    focusNextAsked.store(false, std::memory_order_relaxed);
    focusNextState.store(0, std::memory_order_relaxed);
    focusSessionNew.store(true, std::memory_order_relaxed);
}
void set_focus_hold_size(bool on) {
    if (focusHoldSize.exchange(on, std::memory_order_relaxed) != on)
        logf("d3d12 multiview: focus textures: hold size %s (ace_multiview_focus_hold_size=%d, read live)",
             on ? "on" : "off", on ? 1 : 0);
}
uint64_t focus_held_frames() {
    return focusHeldFrames.load(std::memory_order_relaxed);
}
void focus_drawn_for_tests(uint32_t& w, uint32_t& h, bool& capped, bool& textures) {
    const uint64_t v = focusDrawnForTests.load(std::memory_order_relaxed);
    w = static_cast<uint32_t>(v >> 34), h = static_cast<uint32_t>(v >> 4 & 0x3FFFFFFF);
    capped = (v & 2) != 0, textures = (v & 1) != 0;
}

namespace impl {

// Focus groups: the one line saying whether they are on and why (at instance creation and when the key changes).
void group_said(bool change) {
    const bool key = groupKey.load(), hooks = aaStateHooked && groupHooksIn && recording.load();
    if (!opts.focusTextures) {
        if (change)
            logf("d3d12 multiview: focus groups %s (ace_multiview_focus_group=%d): no effect, focus textures are off",
                 key ? "on" : "off", key ? 1 : 0);
        return;
    }
    logf("d3d12 multiview: focus groups %s (ace_multiview_focus_group=%d)%s", key && hooks ? "ON" : "off", key ? 1 : 0,
         !key ? ": one bind of the focus textures' targets and one restore per focus draw, as before"
         : !hooks
             ? ": the hooks that follow the graphics state aren't in (one bind per focus draw, as before)"
             : ": a pass's focus draws recorded and drawn after its eyes' draws in one bind of the focus textures' "
               "targets (lists reset from now on)");
}
// Each second with focus groups drawn or kept: groups, draws a group, what drew them (the most first), the draws kept
// per draw and why, the target binds, the CPU the replays and the records took.
void group_second() {
    static uint64_t last[5] = {}, lastWhy[kGrpWhys] = {}, lastKept[kKeeps] = {};
    const uint64_t now[5] = {grpGroups.load(), grpDraws.load(), grpReplayTicks.load(), grpRecordTicks.load(),
                             grpRecordsTimed.load()};
    uint64_t d[5];
    for (int i = 0; i < 5; ++i) d[i] = now[i] - last[i], last[i] = now[i];
    std::pair<uint64_t, int> why[kGrpWhys];
    for (int i = 0; i < kGrpWhys; ++i) {
        const uint64_t v = grpFlushes[i].load();
        why[i] = {v - lastWhy[i], i};
        lastWhy[i] = v;
    }
    std::string kept;
    uint64_t keptN = 0;
    std::pair<uint64_t, int> keptBy[kKeeps];
    for (int i = 0; i < kKeeps; ++i) {
        const uint64_t v = grpKept[i].load(), dv = v - lastKept[i];
        lastKept[i] = v;
        keptBy[i] = {dv, i};
        if (dv) kept += (kept.empty() ? "" : ", ") + std::to_string(dv) + " " + kGroupKeepNames[i], keptN += dv;
    }
    if (!d[0] && !keptN) return;
    // Once a session, the first second with split draws: the share of them grouped, the most common reasons for the
    // rest; a warning under 90% while the key is on (each kept draw switches targets twice).
    static bool shareSaid = false;
    if (!std::exchange(shareSaid, true)) {
        std::sort(std::begin(keptBy), std::end(keptBy), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string top;
        for (int i = 0; i < 3 && keptBy[i].first; ++i)
            top +=
                (top.empty() ? "" : ", ") + std::to_string(keptBy[i].first) + " " + kGroupKeepNames[keptBy[i].second];
        const uint64_t all = d[1] + keptN;
        const double pct = all ? 100.0 * static_cast<double>(d[1]) / static_cast<double>(all) : 0.0;
        const bool low = pct < 90.0 && groupKey.load(std::memory_order_relaxed);
        logf(
            "d3d12 multiview: focus groups: %s%.1f%% of the split draws grouped (%llu of %llu in the last second); per "
            "draw: %s%s",
            low ? "WARNING: only " : "", pct, static_cast<unsigned long long>(d[1]),
            static_cast<unsigned long long>(all), top.empty() ? "none" : top.c_str(),
            low ? " (each one binds and restores the focus targets: ~5 us of GPU each)" : "");
    }
    std::sort(std::begin(why), std::end(why), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string by;
    for (int i = 0; i < 4 && why[i].first; ++i)
        by += (by.empty() ? "" : ", ") + std::to_string(why[i].first) + " " + kGroupWhyNames[why[i].second];
    static uint64_t lastBinds = 0;
    const uint64_t binds = compBinds.load(), dBinds = binds - lastBinds;
    lastBinds = binds;
    logf(
        "d3d12 multiview: focus groups: last second %llu groups of %llu focus draws (%.1f a group; drawn at: %s), %llu "
        "target binds; %llu stereo draws kept per draw (%s); CPU: replays %.2f ms, records %.2f us a draw",
        static_cast<unsigned long long>(d[0]), static_cast<unsigned long long>(d[1]),
        d[0] ? static_cast<double>(d[1]) / static_cast<double>(d[0]) : 0.0, by.empty() ? "none" : by.c_str(),
        static_cast<unsigned long long>(dBinds), static_cast<unsigned long long>(keptN),
        kept.empty() ? "none" : kept.c_str(), ms(d[2]), d[4] ? ms(d[3]) * 1000.0 / static_cast<double>(d[4]) : 0.0);
}

}  // namespace impl
// While a set is in use: the last second's focus draws into the textures, binds, skips by reason, copies, barriers.
void comp_second() {
    static uint64_t last[5] = {}, lastSkip[kCompSkips] = {};
    const uint64_t now[5] = {compDraws.load(), compBinds.load(), compCopies.load(), compBarriers.load(), 0};
    uint64_t d[5];
    for (int i = 0; i < 4; ++i) d[i] = now[i] - last[i], last[i] = now[i];
    std::string skips;
    uint64_t skipped = 0;
    for (int i = 1; i < kCompSkips; ++i) {
        const uint64_t v = compSkips[i].load(), dv = v - lastSkip[i];
        lastSkip[i] = v;
        if (dv) skips += (skips.empty() ? "" : ", ") + std::to_string(dv) + " " + kCompSkipNames[i], skipped += dv;
    }
    if (!compNow && !d[0] && !skipped) return;
    auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: focus textures: last second: %llu focus draws into them, %llu target binds, %llu skipped "
        "(%s), %llu copies, %llu barriers mirrored; %s",
        u(d[0]), u(d[1]), u(skipped), skips.empty() ? "none" : skips.c_str(), u(d[2]), u(d[3]),
        compNow ? (std::to_string(compNow->rooms.size()) + " textures of " + std::to_string(2 * compNow->focusW) + "x" +
                   std::to_string(compNow->focusH) + " in use")
                      .c_str()
                : "none in use");
}

}  // namespace simqvfr::mv12
