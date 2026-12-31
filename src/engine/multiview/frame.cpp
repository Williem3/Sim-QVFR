// A frame: live eyes asked, the focus jitter and texture detail, and frame().
#include "engine/multiview/frame.h"
#include "engine/multiview/framegen_live.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/live_mirror.h"
#include "engine/multiview/shadow_dump.h"
#include "engine/multiview/dispatch_probe.h"
#include "engine/multiview/live_specks.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/ghost_audit.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/mask_scaled.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/deferred_camera.h"
#include "engine/multiview/start.h"
#include "engine/multiview/frame_checks.h"
#include "engine/multiview/focus_frame.h"
#include "engine/multiview/msaa_diag.h"
#include "engine/multiview/live_gpu_time.h"
#include "engine/multiview/live_ahead.h"
#include "engine/multiview/focus_corners.h"
#include "engine/multiview/sky_eye.h"
#include "engine/d3d12_multiview_msaa_diag.h"

namespace simqvfr::mv12 {

bool liveAskedNow = false;
void live_ask(const Geometry& g) {
    LiveSettle& settle = liveSettle;
    settle.frames = std::max<uint32_t>(1, liveSettleFrames.load(std::memory_order_relaxed));
    float x = 1, y = 1;
    if (const uint64_t a = liveAsked.load(std::memory_order_relaxed)) {
        const uint32_t lo = static_cast<uint32_t>(a), hi = static_cast<uint32_t>(a >> 32);
        std::memcpy(&x, &lo, sizeof(x));
        std::memcpy(&y, &hi, sizeof(y));
    }
    // (a new share: a held pass tried again; one known to hold still only once what it depends on changed)
    const bool newShare = settle.step(x, y);
    const bool held = liveSticky.load(std::memory_order_relaxed) != 0;
    const uint64_t stillAt = liveStillAt.load(std::memory_order_relaxed);
    const uint64_t context = stillAt ? live_context_now() : 0;
    const LiveRetry retry = live_retry(held, stillAt, context, newShare);
    if (retry == LiveRetry::kTry) {
        if (stillAt)
            logf(
                "d3d12 multiview: live eyes: shader %016llx's pass tried again: the eye atlas's rooms, the game's "
                "AA or post path or the rules changed since it held",
                static_cast<unsigned long long>(liveStickyShader.load(std::memory_order_relaxed)));
        liveStillAt.store(0, std::memory_order_relaxed);
        liveSticky.store(0, std::memory_order_relaxed);
    } else if (retry == LiveRetry::kKeep) {
        logf(
            "d3d12 multiview: live eyes: a new share asked (%.0f%% x %.0f%%): held still at the launch size, no new "
            "try (shader %016llx's pass holds and nothing it depends on changed: no focus textures made for it)",
            settle.takenX * 100, settle.takenY * 100,
            static_cast<unsigned long long>(liveStickyShader.load(std::memory_order_relaxed)));
    }
    const bool asked = settle.takenX < kLiveEyeFullShare || settle.takenY < kLiveEyeFullShare;
    LiveHold hold = live_hold(true, true, g.eyeW, g.eyeH,
                              framegen_holds_live(framegen_on(), framegen_takes_live_eyes()), opts.focusTextures);
    hold = live_msaa_hold(hold, liveAtlasMsaa.load(std::memory_order_relaxed),
                          liveSlice1MsaaOn.load(std::memory_order_relaxed));
    if (hold == LiveHold::kNone && liveModHold.load(std::memory_order_relaxed)) hold = LiveHold::kMod;
    if (hold == LiveHold::kNone && liveSticky.load(std::memory_order_relaxed))
        hold = static_cast<LiveHold>(liveSticky.load(std::memory_order_relaxed));
    // Slice-1 mode: the eyes by their own call, the focus views in slice 1: no focus textures for the region; else
    // (the focus fitting slice 1) the set comp_frame makes for the region, in use before the eyes are drawn live.
    uint64_t oneCall = liveSlice1OneCallAt.load(std::memory_order_relaxed);
    if (oneCall && oneCall != live_context_now()) {  // (what it depends on changed: slice 1 tried again)
        liveSlice1OneCallAt.store(0, std::memory_order_relaxed);
        oneCall = 0;
        logf("d3d12 multiview: live eyes: slice 1 tried again: the rooms, the post path or the rules changed");
    }
    const char* slice1Refused = live_slice1_refused(
        liveSlice1Key.load(std::memory_order_relaxed), doublingOn.load(std::memory_order_relaxed),
        focusCullMode.load(std::memory_order_relaxed) != 0 && !splitOff.load(std::memory_order_relaxed),
        live_slice1_msaa_counts(liveAtlasMsaa.load(std::memory_order_relaxed),
                                liveSlice1MsaaOn.load(std::memory_order_relaxed)),
        oneCall != 0);
    if (oneCall && liveStickyOneCall.exchange(false, std::memory_order_relaxed) &&
        liveSticky.load(std::memory_order_relaxed) == static_cast<int>(LiveHold::kPass) && hold == LiveHold::kPass) {
        liveSticky.store(0, std::memory_order_relaxed);  // (the one-call draw's hold: the set path serves it now)
        hold = LiveHold::kNone;
    }
    liveSlice1Now.store(asked && !slice1Refused, std::memory_order_relaxed);
    static const char* saidSlice1 = "";
    if (asked && slice1Refused != saidSlice1) {
        saidSlice1 = slice1Refused;
        if (slice1Refused)
            logf(
                "d3d12 multiview: live eyes: slice 1 can't serve the live region (%s): the focus textures for it, as "
                "before",
                slice1Refused);
        else
            logf(
                "d3d12 multiview: live eyes: slice 1: the eyes by their own call with the live constants, the focus "
                "views in slice 1 at the launch size's constants and their size: no focus textures for the region");
    }
    liveWantsSet = live_wants_set(asked, hold) && slice1Refused;
    liveAskedNow = asked;
    liveHoldNow = hold;
}
// [experiment] ace_multiview_live_block (live, 16 by default): live sizes in whole blocks of it (16, 32 or 64).
std::atomic<uint32_t> liveBlock{kLiveEyeBlock};
void live_frame(Geometry& g) {
    static LiveEyes saidEyes{};
    static LiveHold saidHold = LiveHold::kNone;
    static const char* saidSetWhy = nullptr;
    const LiveSettle& settle = liveSettle;
    const bool asked = liveAskedNow;
    LiveHold hold = liveHoldNow;
    if (hold == LiveHold::kNone) hold = live_set_hold(liveWantsSet, compNow != nullptr, liveSetWhy);
    if (hold == LiveHold::kNoSet && liveSetWhy && liveSetWhy != saidSetWhy)
        logf("d3d12 multiview: live eyes: the focus textures for the live region aren't made: %s", liveSetWhy);
    saidSetWhy = hold == LiveHold::kNoSet ? liveSetWhy : nullptr;
    const uint32_t block = liveBlock.load(std::memory_order_relaxed);
    const LiveEyes le = hold == LiveHold::kNone ? live_eye_size(g.eyeW, g.eyeH, settle.takenX, settle.takenY, block)
                                                : live_eye_size(g.eyeW, g.eyeH, 1, 1);
    g.liveW = le.w;
    g.liveH = le.h;
    {  // (the frames back at the launch size draw the outside again: a region asked after them cleared again)
        static bool wasOn = false;
        if (wasOn && !le.on()) liveClearEpoch.fetch_add(1, std::memory_order_relaxed);
        wasOn = le.on();
    }
    {  // (the menu's and the launcher's: live_eyes_state)
        LiveEyesState st;
        st.offered = st.seen = true;
        st.hold = static_cast<int>(hold);
        st.askedX = static_cast<float>(settle.takenX), st.askedY = static_cast<float>(settle.takenY);
        st.launchW = g.eyeW, st.launchH = g.eyeH, st.liveW = le.w, st.liveH = le.h;
        st.still = hold == LiveHold::kPass && liveStillAt.load(std::memory_order_relaxed) != 0;
        AcquireSRWLockExclusive(&liveStateLock);
        liveState = st;
        ReleaseSRWLockExclusive(&liveStateLock);
    }
    if (asked && hold != LiveHold::kNone && hold != saidHold)
        logf("d3d12 multiview: live eyes: held at the launch size %ux%u (asked %.0f%% x %.0f%%): %s", g.eyeW, g.eyeH,
             settle.takenX * 100, settle.takenY * 100, live_hold_name(hold));
    saidHold = asked ? hold : LiveHold::kNone;
    if (le == saidEyes) return;
    saidEyes = le;
    if (le.on())
        logf(
            "d3d12 multiview: live eyes: on (launch %ux%u -> live %ux%u, %.0f%% x %.0f%%, whole %u-pixel blocks, "
            "ace_multiview_live_block): the eyes drawn into the region, the focus views at the launch size's constants",
            g.eyeW, g.eyeH, le.w, le.h, le.fx() * 100, le.fy() * 100, live_block_of(block));
    else
        logf("d3d12 multiview: live eyes: off (the launch size %ux%u)%s", g.eyeW, g.eyeH,
             hold != LiveHold::kNone && asked ? ": held" : "");
}
// Live eyes' constants, each second they ran: copies made (and their bytes), eye calls patched, root constant words.
void live_consts_second() {
    static uint64_t last[10] = {};
    const uint64_t now[10] = {liveCopies.load(),      liveCopyBytes.load(),      liveBoundCalls.load(),
                              liveConstWords.load(),  liveRoomShort.load(),      liveCutDispatches.load(),
                              liveRectClears.load(),  liveTwinDispatches.load(), liveCopiesStale.load(),
                              livePipesDropped.load()};
    if (std::memcmp(now, last, sizeof(now)) == 0) return;
    const auto d = [&](int i) { return static_cast<unsigned long long>(now[i] - last[i]); };
    logf(
        "d3d12 multiview: live eyes: constants last second: copies %llu (%llu KB), eye calls patched %llu, root "
        "constant words %llu, copies refused for room %llu; dispatches cut %llu, rect clears scaled %llu, twin "
        "dispatches %llu; copies made again after a copy wrote their buffer %llu, released pipelines forgotten %llu",
        d(0), d(1) / 1024, d(2), d(3), d(4), d(5), d(6), d(7), d(8), d(9));
    std::memcpy(last, now, sizeof(now));
}
void live_second() {
    live_consts_second();
    live_ahead_second();  // (the patches by source, and how many went ahead)
    live_upscaler_second();
    static uint64_t lastScaled = 0, lastCleared = 0;
    const uint64_t sc = liveScaledPasses.load(std::memory_order_relaxed),
                   cl = liveOutsideClears.load(std::memory_order_relaxed);
    static uint64_t lastMoved = 0, lastUav = 0, lastEye = 0, lastEyeClear = 0;
    const uint64_t mo = liveMovedCopies.load(std::memory_order_relaxed), uc = liveUavClears.load();
    const uint64_t ec = liveEyeCopies.load(std::memory_order_relaxed), ex = liveEyeClears.load();
    if (sc == lastScaled && cl == lastCleared && mo == lastMoved && uc == lastUav && ec == lastEye &&
        ex == lastEyeClear)
        return;
    logf(
        "d3d12 multiview: live eyes: last second: passes scaled %llu, outside clears %llu (compute rooms %llu), copies "
        "moved %llu, eye texture copies moved %llu, eye textures cleared outside %llu",
        static_cast<unsigned long long>(sc - lastScaled), static_cast<unsigned long long>(cl - lastCleared),
        static_cast<unsigned long long>(uc - lastUav), static_cast<unsigned long long>(mo - lastMoved),
        static_cast<unsigned long long>(ec - lastEye), static_cast<unsigned long long>(ex - lastEyeClear));
    lastEye = ec;
    lastEyeClear = ex;
    lastUav = uc;
    lastScaled = sc;
    lastCleared = cl;
    lastMoved = mo;
}

// Focus quality's jitter per frame, after comp_frame (the drawn and output sizes known): the core's own for focus views
// drawn below their output size (g.shift with coreShift), the game's predicted jitter taken out. Nothing at a share of
// 1: the slot's constants as before.
bool focus_below(const Geometry& g) {
    return g.renderScale < 1.0f && g.outW && g.outH && (g.outW != g.focusW || g.outH != g.focusH);
}
void focus_jitter_frame(Geometry& g, uint64_t n) {
    static std::string jitSaid = "none";  // (frame() runs on one thread at a time)
    std::string jit = "none";
    if (focus_below(g)) {
        if (!focusJitterKey.load(std::memory_order_relaxed)) {
            jit = "the game's kept: ace_multiview_focus_jitter=0";
        } else if (shiftFallback.load(std::memory_order_relaxed)) {
            jit = jitterDisagreed.load(std::memory_order_relaxed)
                      ? "the game's kept for the session: the jitter check disagreed (its lines above)"
                      : "the game's kept for the session: images drawn with two constant slots";
        } else if (!opts.focusAa) {
            jit = "the game's kept: its jitter isn't measured (no focus AA)";
        } else {
            float pred[2][2] = {};
            bool known = true;
            size_t period = 0;
            std::string why;
            {
                std::lock_guard<std::mutex> lock(proj.seqLock);
                for (int e = 0; e < 2; ++e) known = proj.seq[e].at(n + 1, pred[e]) && known;
                period = proj.seq[0].period();
                if (!known) why = proj.seq[0].v.empty() ? proj.why : "no period in its sequence yet";
            }
            if (!known) {
                jit = "the game's kept: its jitter can't be predicted (" + why + ")";
            } else {
                uint32_t rect[2][4];
                float density[2];
                focus_rects(g, rect, density);
                const uint32_t phases = dlss::jitter_phases(g.renderScale);
                float own[2];
                focus_own_jitter(n, phases, own);
                // (pred: the measured drawn jitter, proj.seq, never the game's NGX value: ACE's x there is 2x)
                for (int e = 0; e < 2; ++e) focus_core_shift(own, pred[e], density, g.shift[e]);
                std::memcpy(g.predicted, pred, sizeof(pred));
                g.coreShift = true;
                char t[200];
                std::snprintf(t, sizeof(t),
                              "ours, %u phases (%.0f%% drawn; the game's %zu-frame sequence predicted and taken out, "
                              "rows 2-5 and camera motion moved with it)",
                              phases, g.renderScale * 100.0, period);
                jit = t;
            }
        }
    }
    static uint64_t shiftFrame = 0;  // (followed a ring's length after: lists may still draw a shifted slot)
    if (g.coreShift) shiftFrame = n;
    shiftWatchOn.store(g.coreShift || (shiftFrame && n < shiftFrame + kFrames), std::memory_order_relaxed);
    if (jit != jitSaid) {
        jitSaid = jit;
        logf("d3d12 multiview: focus upscale: jitter: %s", jit.c_str());
    }
}
// Focus quality's texture detail per frame: row 6.z's levels for focus views drawn below their output size (0: none,
// the constants as before).
float focus_mip_frame(const Geometry& g) {
    static std::string mipSaid = "none";
    std::string line = "none";
    float mip = 0.0f;
    if (focus_below(g)) {
        if (!focusMipKey.load(std::memory_order_relaxed)) {
            line = "none: ace_multiview_focus_mip=0";
        } else if (!mipFocusTwins.load(std::memory_order_relaxed)) {
            line = "none: the twins were made without it (focus textures off at the start)";
        } else {
            mip = focus_mip_clamp(focus_mip_levels(g.focusW, g.focusH, g.outW, g.outH));
            char t[160];
            std::snprintf(t, sizeof(t), "focus %+.2f mip level(s) (drawn %ux%u of %ux%u), the eyes as set", mip,
                          g.focusW, g.focusH, g.outW, g.outH);
            line = t;
        }
    }
    if (line != mipSaid) {
        mipSaid = line;
        logf("d3d12 multiview: focus upscale: texture detail: %s", line.c_str());
    }
    return mip;
}

// [experiment] ace_multiview_live_mask_fix (live, 1 by default): the focus views' unresolved mask reads at the live
// share (row 15.zw; 0: at the launch layout, as before that fix).
std::atomic<bool> liveMaskFix{true};
// [experiment] ace_multiview_live_read_fix (live, 1 by default): the focus twins' screen reads by an index at the live
// share (row 15.xy; 0: at the launch layout, as before that fix).
std::atomic<bool> liveReadFix{true};
// [experiment] ace_multiview_live_tile_fix (live, 1 by default): the focus twins' screen-tile lookups at the live share
// (row 15.xy; 0: at the launch layout, as before that fix).
std::atomic<bool> liveTileFix{true};
int liveMirrorFixSaid = -1;  // ([experiment] ace_multiview_live_mirror_fix: its in-force line on each change)
constexpr uint64_t kTileSummaryFrames = 600;  // (the screen-tile summary line looked at every 600 frames)

void frame(const Geometry& given) {
    Geometry g = given;  // (focus textures: the size drawn in them, comp_frame)
    if (opts.focusAa) proj_read(g);
    sky_eye_frame();                     // (the sky's grid against both eyes: its line once and on a change)
    if (aa_auto()) release_held(false);  // (the captures of our deferred lists that finished)
    const uint64_t n = frames.fetch_add(1) + 1;
    leave_out_frame(n);  // ([experiment] ace_multiview_leave_out: the set asked taken, its confirmation line)
    twin_boost_frame();
    msaa_diag_frame();  // (the resolve census's per-second line, with its key)
    if (n == 1) {
        size_t queued;
        {
            std::lock_guard<std::mutex> lock(jobMutex);
            queued = jobs.size();
        }
        jobWake.notify_all();  // (twinsEarly off: the worker compiles from the first frame on)
        poolBusyAtFirstFrame.store(poolBusy.load());
        const ULONGLONG t0 = sessionTick.load();
        logf(
            "d3d12 multiview: first frame %.1f s after the session; %zu twin(s) still queued, %llu made so far (our "
            "threads busy %.1f s before it); the game's pipeline library: %llu found, %llu not (compiled by the game), "
            "%llu pipelines made, "
            "%llu "
            "with a cached blob of the game's (%llu refused); second slices %s, root append %s",
            t0 ? (GetTickCount64() - t0) / 1000.0 : -1.0, queued, static_cast<unsigned long long>(count(kTwinsMade)),
            ms(poolBusy.load()) / 1000.0, static_cast<unsigned long long>(count(kLibraryHits)),
            static_cast<unsigned long long>(count(kLibraryMisses)),
            static_cast<unsigned long long>(count(kPipelinesMade)),
            static_cast<unsigned long long>(count(kCachedGiven)),
            static_cast<unsigned long long>(count(kCachedRefused)), opts.rooms ? "on" : "OFF",
            opts.root ? "on" : "OFF");
        firstFrameTick.store(GetTickCount64());
        log_hook_times();
    }
    doubling_frame();
    gate_frame();
    if (prof::on()) {
        prof::Extras e;
        e.doubled = count(kDoubledDraws);
        e.doubledIndirect = count(kDoubledIndirect);
        e.perEye = count(kPerEyeDoubled);
        e.focusOn = focusOn.load(std::memory_order_acquire);
        prof::frame(e, GetTickCount64());
    }
    vram_frame();
    if (opts.framegen) fg_second();
    if (focusCullMode.load(std::memory_order_relaxed) == 1) {  // (focus culling: its samples that ran, idle setups)
        cull_read(false);
        cull_prune();
    }
    if (opts.census) census_frame(n);
    if (pendingCount.load(std::memory_order_relaxed)) {  // (stage 3: a hand-back the game never moved: dropped)
        std::lock_guard<std::mutex> lock(handLock);
        const size_t before = pendingHands.size();
        pendingHands.erase(std::remove_if(pendingHands.begin(), pendingHands.end(),
                                          [&](const HandBack& h) { return h.frame + 2 < n; }),
                           pendingHands.end());
        if (const size_t gone = before - pendingHands.size()) {
            bump(kHandBacksDropped, gone);
            if (say(kSayHandBack, 8))
                logf(
                    "d3d12 multiview: dlss: %zu focus output(s) dropped: the game didn't move its output into a room "
                    "texture within two frames",
                    gone);
        }
        pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
    }
    if (opts.stages & kStagePost) post_frame();
    {  // the debug source for the frames from now on: last frame's most drawn first render target
        AcquireSRWLockExclusive(&tallyLock);
        ID3D12Resource* best = nullptr;  // the most colour-like format, then the most focus passes
        uint64_t most = 0;
        int rank = 0;
        for (const auto& [r, k] : tallies) {
            Room room;
            if (!room_of(r, &room)) continue;
            const int rk = colour_rank(room.format);
            if (rk > rank || (rk == rank && k > most)) {
                rank = rk;
                most = k;
                best = r;
            }
        }
        talliesLast.swap(tallies);
        tallies.clear();
        slice1Drawn.frame();
        ReleaseSRWLockExclusive(&tallyLock);
        if (best) debugSource.store(best);
    }
    {  // what the debug compose let go 16 frames ago
        std::lock_guard<std::mutex> lock(debug.graveLock);
        debug.grave.erase(
            std::remove_if(debug.grave.begin(), debug.grave.end(), [&](const auto& e) { return e.first <= n; }),
            debug.grave.end());
    }
    live_mirror_frame();  // (the mirror pass's retired objects, the same way)
    lg_frame();           // (live gpu time: the lists whose frames passed read, a line a second)
    dprobe_frame();       // (dispatch probes, a mod's diagnostic: a round once a second, shots handed back)
    live_specks_frame();  // ([experiment] ace_multiview_live_specks_log: its readbacks' lines)
    std::string why;
    if (!geometry_usable(g, 1.0, 0.0, &why) || !g.focusW || !g.focusH) {
        if (say(kSayGeometry, 4))
            logf("d3d12 multiview: a frame's focus geometry ignored (%s): the last one stays",
                 why.empty() ? "no focus size" : why.c_str());
        return;
    }
    if (!constantsMapped) return;
    if (opts.liveEyes) live_ask(g);
    const bool liveOld = liveOrderOld.load(std::memory_order_relaxed);
    if (opts.liveEyes && liveOld) live_frame(g);  // (the tests' control: the region decided with last frame's set)
    comp_frame(g);
    if (opts.liveEyes && !liveOld) live_frame(g);  // (the region with the set comp_frame left in use this frame)
    shadow_dump_frame(g);                          // ([experiment] ace_multiview_shadow_dump: off unless 1)
    if (opts.liveEyes) live_mixed_frame();         // (the last frames' focus draws at another share than the eyes')
    focus_jitter_frame(g, n);                   // (focus quality: our shift into g)
    const float focusMip = focus_mip_frame(g);  // (focus quality: row 6.z's levels)
    const uint32_t next = (frameSlot.load() + 1) % kFrames;
    uint32_t maskValues[32];
    const uint64_t maskBits =
        masks_frame(next, maskValues, compNow.get());  // (focus screen masks: the slots resolved, their tables)
    float rows[kRows * 4];
    const float eyeMips = mipEyes.load(std::memory_order_relaxed);
    // (the game's mask reads in a focus view, and a producer's eye-size reads: x the live region's share, row 15.zw;
    // 0 at the launch size. Row 15 holds no slot's value: kMaskSlots is 8.)
    const LiveEyes liveNow = opts.liveEyes ? live_of(g) : LiveEyes{};
    const float liveX = static_cast<float>(1.0 - liveNow.fx()), liveY = static_cast<float>(1.0 - liveNow.fy());
    // ([experiment] ace_multiview_live_mask_fix=0: the game's mask reads in a focus view at the launch layout, 15.zw 0
    // in the focus, no-mask and per-eye rows, as before the fix; a producer's eye-size reads keep theirs)
    const bool maskFix = liveMaskFix.load(std::memory_order_relaxed);
    const float maskX = maskFix ? liveX : 0.0f, maskY = maskFix ? liveY : 0.0f;
    if (static int maskFixSaid = -1; maskFixSaid != (maskFix ? 1 : 0)) {
        maskFixSaid = maskFix ? 1 : 0;
        logf("d3d12 multiview: live mask fix: in force: %s (ace_multiview_live_mask_fix=%d, read live)",
             maskFix ? "on" : "off", maskFixSaid);
    }
    const bool readFix = liveReadFix.load(std::memory_order_relaxed);
    const float readX = readFix ? liveX : 0.0f, readY = readFix ? liveY : 0.0f;
    if (static int readFixSaid = -1; readFixSaid != (readFix ? 1 : 0)) {
        readFixSaid = readFix ? 1 : 0;
        logf("d3d12 multiview: live read fix: in force: %s (ace_multiview_live_read_fix=%d, read live)",
             readFix ? "on" : "off", readFixSaid);
    }
    if (const bool mirrorFix = liveMirrorFix.load(std::memory_order_relaxed);
        static_cast<int>(mirrorFix) != liveMirrorFixSaid) {
        liveMirrorFixSaid = mirrorFix ? 1 : 0;
        logf("d3d12 multiview: live mirror fix: in force: %s (ace_multiview_live_mirror_fix=%d, read live)",
             mirrorFix ? "on" : "off", liveMirrorFixSaid);
    }
    const bool tileFix = liveTileFix.load(std::memory_order_relaxed);
    // (row 14: the eye's launch and live sizes in pixels, x then y; all 0 at the launch size or with the key off)
    float tileRow[4] = {};
    if (tileFix && liveNow.on())
        for (int a = 0; a < 2; ++a) {
            tileRow[2 * a] = static_cast<float>(a ? liveNow.launchH : liveNow.launchW);
            tileRow[2 * a + 1] = static_cast<float>(a ? liveNow.h : liveNow.w);
        }
    if (static int tileFixSaid = -1; tileFixSaid != (tileFix ? 1 : 0)) {
        tileFixSaid = tileFix ? 1 : 0;
        logf("d3d12 multiview: live tile fix: in force: %s (ace_multiview_live_tile_fix=%d, read live)",
             tileFix ? "on" : "off", tileFixSaid);
    }
    if (n % kTileSummaryFrames == 0) {  // (the twins' screen-tile lookups so far: a line when they changed)
        uint64_t shaders = 0, lookups = 0, shadersLeft = 0, lookupsLeft = 0, strays = 0;
        tile_counts(shaders, lookups, shadersLeft, lookupsLeft, strays);
        static uint64_t tilesSaid = 0;
        if (const uint64_t sum = shaders + (lookups << 16) + (shadersLeft << 32) + (lookupsLeft << 48) + (strays << 56);
            sum != tilesSaid) {
            tilesSaid = sum;
            logf(
                "d3d12 multiview: live tile fix: twins so far: %llu pixel shader(s) with screen tiles, %llu "
                "lookup(s) rewritten, %llu lookup(s) left (in %llu shader(s)), %llu stray pixel / 16 value(s)",
                static_cast<unsigned long long>(shaders), static_cast<unsigned long long>(lookups),
                static_cast<unsigned long long>(lookupsLeft), static_cast<unsigned long long>(shadersLeft),
                static_cast<unsigned long long>(strays));
        }
    }
    if (n % kTileSummaryFrames == 0) {  // (the twins' screen reads so far: a line when they changed)
        uint64_t shaders = 0, reads = 0, shadersLeft = 0, left = 0, alike = 0, notAtPos = 0;
        std::string at;
        read_counts(shaders, reads, shadersLeft, left, alike, notAtPos, at);
        static uint64_t readsSaid = 0;
        static std::string atSaid;
        if (const uint64_t sum =
                shaders + (reads << 12) + (shadersLeft << 28) + (left << 36) + (alike << 44) + (notAtPos << 56);
            sum != readsSaid || at != atSaid) {
            readsSaid = sum;
            atSaid = at;
            logf(
                "d3d12 multiview: live mask fix: twins so far: %llu pixel shader(s) with screen reads by an index, "
                "%llu read(s) rewritten, %llu read(s) left (in %llu shader(s)), %llu looked alike, %llu not at the "
                "position; indexes: %s",
                static_cast<unsigned long long>(shaders), static_cast<unsigned long long>(reads),
                static_cast<unsigned long long>(left), static_cast<unsigned long long>(shadersLeft),
                static_cast<unsigned long long>(alike), static_cast<unsigned long long>(notAtPos),
                at.empty() ? "none" : at.c_str());
        }
    }
    static_assert(dxil::kMaskSlots <= 4 * (dxil::kTileLiveRow - dxil::kMaskValueRow),
                  "rows 14 and 15 hold no slot's value");
    static_assert(dxil::kTileLiveRow + 1 == dxil::kProducerLiveRow, "row 14 the tiles', row 15.zw the masks'");
    // (row 14 the screen tiles' sizes, 15.zw the masks' or a producer's share; mask_bits writes over both)
    // (15.xy the screen reads' share: every focus row, 0 in the eyes' own)
    // (rows 10-13 the sky eye fix's remaps: the left eye's, the right eye's; a per-eye buffer its own eye's in both)
    float skyRows[2][8];
    const uint32_t skyGen = sky_rows_gen();  // (a pair let go while these rows are copied: no pair in the slot after)
    sky_eye_rows(skyRows);
    sky_eye_slot(next, skyRows);  // (this slot's draws split their eyes by the twin only where these rows remap)
    static_assert(
        dxil::kMaskValueRow * 4 + dxil::kMaskSlots <= dxil::kSkyRow * 4 && dxil::kSkyRow + 4 == dxil::kTileLiveRow,
        "rows 10-13 hold no slot's value");
    fog_publish(next, skyRows);
    int skyEye = -1;  // (-1: both eyes; 0 or 1: a per-eye buffer's)
    const auto live_row = [&rows, &tileRow, &skyRows, &skyEye, readX, readY](float x, float y, bool focusRow = true) {
        for (int e = 0; e < 2; ++e)
            std::memcpy(&rows[(dxil::kSkyRow + 2 * e) * 4], skyRows[skyEye < 0 ? e : skyEye], sizeof(skyRows[0]));
        std::memcpy(&rows[dxil::kTileLiveRow * 4], tileRow, sizeof(tileRow));
        rows[dxil::kReadLiveRow * 4 + 0] = focusRow ? readX : 0.0f;
        rows[dxil::kReadLiveRow * 4 + 1] = focusRow ? readY : 0.0f;
        rows[dxil::kProducerLiveRow * 4 + 2] = x;
        rows[dxil::kProducerLiveRow * 4 + 3] = y;
    };
    for (int focus = 0; focus < 2; ++focus) {
        remap_rows(g, focus != 0, rows);
        comp_scale_rows(rows);
        periphery_mip_rows(rows, eyeMips, 0.0f);  // (row 6.y, z: the twins' per-view mip bias)
        if (focus) shift_pixel_rows(g, rows);     // (focus quality's shift: rows 2-5 with it)
        if (focusMip != 0.0f) focus_mip_rows(rows, focusMip);
        if (focus) {                              // (the flag-0 constants: none, the eye masks)
            live_row(maskX, maskY);
            std::memcpy(constantsMapped + (next * kViewsPerFrame + kRowFocusNoMasks) * kCbvBytes, rows, sizeof(rows));
            if (volume_rule_asked()) fog_snapshot(next, 2, rows);
            mask_bits(rows, maskBits, maskValues);
            live_row(maskX, maskY);
        } else {
            live_row(0.0f, 0.0f, false);  // (the eyes' own: never read in an eye; as remap_rows left them, 0)
        }
        std::memcpy(constantsMapped + (next * kViewsPerFrame + focus) * kCbvBytes, rows, sizeof(rows));
        if (volume_rule_asked()) fog_snapshot(next, focus, rows);
        if (!focus) sky_rows_test_hook();  // (the tests: pairs let go in the middle of the copies)
    }
    for (int e = 0; e < 2; ++e) {
        skyEye = e;
        per_eye_rows(g, e, rows);  // (4, 5: as these, no slot resolved: the eye masks)
        shift_per_eye_rows(g, e, rows);
        if (focusMip != 0.0f) focus_mip_rows(rows, focusMip);
        comp_scale_rows(rows);
        // (a producer's reads at the eye-atlas UV of the eyes' own textures, and the game's mask reads in a focus
        // view: x the live region's share, 15.zw)
        live_row(maskX, maskY);
        std::memcpy(constantsMapped + (next * kViewsPerFrame + 4 + e) * kCbvBytes, rows, sizeof(rows));
        live_row(liveX, liveY);  // (a producer's eye-size reads: always the live share)
        for (uint32_t u = 0; u < (1u << kMaskUnmappedPlaces); ++u) {  // (a producer's eye-resolution bindings)
            std::memcpy(&rows[31], &u, sizeof(u));
            std::memcpy(constantsMapped + (next * kViewsPerFrame + 6 + e * (1u << kMaskUnmappedPlaces) + u) * kCbvBytes,
                        rows, sizeof(rows));
        }
        rows[31] = 0;
        mask_bits(rows, maskBits, maskValues);
        live_row(maskX, maskY);  // (the game's mask reads in its focus view)
        std::memcpy(constantsMapped + (next * kViewsPerFrame + 2 + e) * kCbvBytes, rows, sizeof(rows));
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);  // (the copies before the count's second read)
    if (sky_rows_gen() != skyGen) sky_rows_unpaired(next);
    // (focus textures: the set and the slot made for it published as one: a list reset takes both, new_list)
    const bool compPublish = opts.focusTextures || compActive;
    std::shared_ptr<const CompSet> compOld;  // (let go after the lock: its textures' destructors take other locks)
    if (compPublish) AcquireSRWLockExclusive(&compLock);
    AcquireSRWLockExclusive(&geometryLock);
    const bool changed = geometry.focusW != g.focusW || geometry.focusH != g.focusH || geometry.capped != g.capped ||
                         geometry.companion != g.companion;
    focus_corners_frame(g);  // ([experiment] multiview_focus_mask: this frame's shape, the clear's and the fill's)
    geometry = g;
    slotGeometry[next] = g;
    ReleaseSRWLockExclusive(&geometryLock);
    slotLive[next].store(opts.liveEyes ? live_pack(liveNow) : 0, std::memory_order_relaxed);
    slotEpoch[next].store(compNow ? compNow->epoch : 0, std::memory_order_relaxed);
    if (compPublish) compOld = std::exchange(compActive, compNow);
    frameSlot.store(next, std::memory_order_release);
    if (compPublish) ReleaseSRWLockExclusive(&compLock);
    if (compPublish || !compRetired.empty()) comp_watch_retired(compOld);
    geometryKnown.store(true, std::memory_order_release);
    if (changed)
        logf("d3d12 multiview: focus views %ux%u each in %s (box %.0f%% x %.0f%% of the eye%s)", g.focusW, g.focusH,
             g.companion ? "focus textures of their own" : "slice 1", g.box * 100, (g.boxY > 0 ? g.boxY : g.box) * 100,
             g.capped ? "; the asked density didn't fit the room: scaled down to fit" : "");
    focus_home_frame(g);  // (report only: where the focus views would live beyond slice 1)
    if (n == 300 && is_active() && !count(kRoomTextures))
        logf(
            "d3d12 multiview: no texture matched the eye atlas (%ux%u, a render target or depth, one layer, made by "
            "the game) in "
            "300 frames: no focus views (an in-game upscaler below native renders smaller)",
            2 * g.eyeW, g.eyeH);
    ghost_frame();  // (the spray ghost's probe sets and bisect clock: off unless their keys are on)
    static uint64_t last[kCounts] = {};
    static ULONGLONG lastTick = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastTick >= 1000) {
        lastTick = now;
        log_rects();
        cull_second();
        flags_second();
        if (opts.focusTextures || compNow) comp_second();
        if (opts.focusMask) focus_corners_second();  // ([experiment] multiview_focus_mask: clears and fills)
        if (opts.focusTextures) group_second();
        if (opts.liveEyes) live_second();
        ghost_second();
        uint64_t c[kCounts];
        for (uint32_t i = 0; i < kCounts; ++i) {
            const uint64_t v = count(static_cast<Count>(i));
            c[i] = v - last[i];
            last[i] = v;
        }
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        logf(
            "d3d12 multiview: last second: %llu stereo pass(es), %llu draws + %llu indirect doubled, %llu stereo "
            "draws without a "
            "twin yet, %llu per-eye draws into room targets (eye only), %llu slice-1 clears, %llu barriers mirrored, "
            "%llu narrowed "
            "copies; in all: %llu room textures (%llu released), %llu root signatures appended (%llu refused), twins "
            "%llu made "
            "(%llu from cache) %llu refused %llu let go, %llu view(s) left single (slots full); debug copies %llu%s",
            u(c[kStereoPasses]), u(c[kDoubledDraws]), u(c[kDoubledIndirect]), u(c[kStereoDrawsNoTwin]),
            u(c[kPerEyeDraws]), u(c[kSliceClears]), u(c[kBarriersMirrored]), u(c[kCopiesNarrowed]),
            u(count(kRoomTextures)), u(count(kRoomsDropped)), u(count(kRootsAppended)), u(count(kRootsRefused)),
            u(count(kTwinsMade)), u(count(kTwinsFromCache)), u(count(kTwinsRefused)), u(count(kTwinsDropped)),
            u(count(kViewSlotsFull)), u(debug.copies.load()), failed.load() ? "; OFF (fail-safe)" : "");
        logf(
            "d3d12 multiview: last second: stereo-pass draws without a focus pass: %llu not a stereo vertex shader, "
            "%llu root "
            "signature refused, %llu pipeline never seen made, %llu twin pending, %llu twin refused; pipelines: %llu "
            "library "
            "loads found, %llu not, %llu made; twins queued %zu; compute pipelines loaded from the library %llu in all",
            u(c[kNoTwinNotStereoVs]), u(c[kNoTwinRootRefused]), u(c[kNoTwinNeverSeen]), u(c[kNoTwinPending]),
            u(c[kNoTwinRefused]), u(c[kLibraryHits]), u(c[kLibraryMisses]), u(c[kPipelinesMade]), queue_length(),
            u(libraryComputeLoads.load(std::memory_order_relaxed)));
        {  // instance doubling: what was doubled, what was left as the game made it and why
            static uint64_t lastLeft[4] = {}, lastEi[kEiLefts] = {}, lastBytes = 0, lastBlock = 0, lastMixed = 0,
                            lastWaits = 0, lastWaitTicks = 0, lastBarriers = 0;
            uint64_t left[4], ei[kEiLefts];
            for (int i = 0; i < 4; ++i) left[i] = leftAlone[i].load() - lastLeft[i], lastLeft[i] += left[i];
            for (int i = 0; i < kEiLefts; ++i) ei[i] = eiLeft[i].load() - lastEi[i], lastEi[i] += ei[i];
            auto delta = [](const std::atomic<uint64_t>& a, uint64_t& last) {
                const uint64_t v = a.load(), d = v - last;
                last = v;
                return d;
            };
            const uint64_t bytes = delta(argBytes, lastBytes), block = delta(blockers, lastBlock),
                           mixed = delta(mixedDraws, lastMixed), waits = delta(twinWaits, lastWaits),
                           waitTicks = delta(twinWaitTicks, lastWaitTicks), bars = delta(argBarriers, lastBarriers);
            uint32_t ringBusy = 0;
            if (argRing.ready.load(std::memory_order_acquire)) {
                uint64_t done[DescriptorRing::kQueues];
                completed_values(done);
                std::lock_guard<std::mutex> lock(argRing.ring->ringLock);
                ringBusy = argRing.ring->ring.busy(done);
            }
            static uint64_t lastBy[kBlockCauses] = {};
            std::string byCause;
            for (int i = 0; i < kBlockCauses; ++i) {
                const uint64_t d = delta(blockedBy[i], lastBy[i]);
                if (d) byCause += (byCause.empty() ? "" : ", ") + std::to_string(d) + " " + kBlockNames[i];
            }
            logf(
                "d3d12 multiview: doubling %s: last second %llu draws + %llu ExecuteIndirect doubled (%llu B of "
                "arguments copied, %llu barriers of ours; ring %u of %u blocks in flight); %llu blocker(s), %llu "
                "drawn mixed in a doubling list, %llu wait(s) for a twin (%.1f ms); left as the game made them: %llu "
                "targets not all rooms, %llu second draw off, %llu too many instances, ExecuteIndirect %llu signature "
                "not seen, %llu no draw argument, %llu past our limits, %llu ring full, %llu no ring, %llu write "
                "state; in all: twins refused %llu, pending %lld, twins whose per-instance step rates were doubled "
                "%llu; blockers by cause: %s",
                mode.sessionOff     ? "OFF for the session"
                : doublingOn.load() ? "on"
                                    : "off",
                u(c[kDoubledDraws]), u(c[kDoubledIndirect]), u(bytes), u(bars), ringBusy, kArgBlocks, u(block),
                u(mixed), u(waits), ms(waitTicks), u(left[static_cast<int>(DoubleVerdict::kTargetsNotRooms)]),
                u(left[static_cast<int>(DoubleVerdict::kSwitchOff)]),
                u(left[static_cast<int>(DoubleVerdict::kTooManyInstances)]), u(ei[kEiNoSignature]), u(ei[kEiNotDraw]),
                u(ei[kEiTooBig]), u(ei[kEiRingFull]), u(ei[kEiNoRing]), u(ei[kEiState]), u(count(kTwinsRefused)),
                static_cast<long long>(stereoPending.load()), u(stepRatesDoubled.load()),
                byCause.empty() ? "none" : byCause.c_str());
            // The argument copy's own GPU work: how many dispatches and barriers of ours the doubled ExecuteIndirects
            // cost (batched: one dispatch a run), and why runs ended.
            static uint64_t lastDispatches = 0, lastBatches = 0, lastCuts[kEiCuts] = {}, lastEis = 0;
            const uint64_t eis = c[kDoubledIndirect], dispatches = delta(argDispatches, lastDispatches),
                           batches = delta(argBatches, lastBatches);
            uint64_t cuts[kEiCuts];
            for (int i = 0; i < kEiCuts; ++i) cuts[i] = delta(argCuts[i], lastCuts[i]);
            if (eis || dispatches || lastEis)
                logf(
                    "d3d12 multiview: ExecuteIndirect copies: last second %llu doubled, %llu batch(es), %llu "
                    "dispatch(es) and %llu barrier(s) of ours (%s); runs ended by %llu barrier, %llu copy or "
                    "dispatch, %llu ExecuteIndirect not doubled, %llu other buffers, %llu full",
                    u(eis), u(batches), u(dispatches), u(bars),
                    opts.eiBatch ? "batched, ace_multiview_ei_batch=1" : "one copy each, ace_multiview_ei_batch=0",
                    u(cuts[kEiCutBarrier]), u(cuts[kEiCutWrite]), u(cuts[kEiCutOtherEi]), u(cuts[kEiCutBuffers]),
                    u(cuts[kEiCutFull]));
            lastEis = eis;
        }
        if (opts.debugImage) {
            uint64_t skip[4];
            for (int i = 0; i < 4; ++i) skip[i] = debugSkipped[i].exchange(0);
            logf(
                "d3d12 multiview: debug: last second %llu pass(es) copied from %p; skipped %llu (another first render "
                "target "
                "than the source), %llu (multisampled), %llu (no geometry yet), %llu (off or failed safe)",
                u(c[kDebugPassesEnded]), static_cast<void*>(debugSource.load()), u(skip[kSkipNotSource]),
                u(skip[kSkipMsaa]), u(skip[kSkipGeometry]), u(skip[kSkipOff]));
        }
        if (opts.stages & kStagePost)
            logf(
                "d3d12 multiview: post: last second %llu full-screen draws + %llu dispatches made again on slice 1, "
                "%llu passes into room textures kept single, %llu veils resampled, %llu left single (heap tail full), "
                "%llu final-output copies",
                u(c[kPostDraws]), u(c[kPostDispatches]), u(c[kPostSingle]), u(c[kVeilsResampled]), u(c[kPostRingFull]),
                u(c[kFinalCopies]));
        if ((opts.stages & kStagePost) && !opts.debugImage) {
            Room sr{};
            ID3D12Resource* scene = post.sceneRoom.load();
            const bool sk = scene && room_of(scene, &sr);
            logf(
                "d3d12 multiview: post: last second focus image source %s; frames with the final pass drawn again "
                "(or within 2 frames of one) %u, without %u; scene colour %p (fmt %d, %u sample(s), %s), %llu "
                "copies of its slice 1 in all",
                focus_from_name(static_cast<FocusFrom>(post.from.load())), post.secondWith, post.secondWithout,
                static_cast<void*>(scene), sk ? static_cast<int>(sr.format) : -1, sk ? sr.samples : 0,
                opts.postChain              ? "unused: the post chain on"
                : post.sceneHow.load() == 1 ? "by the final pass's input lineage"
                : post.sceneHow.load() == 2 ? "fallback: most colour-like, most drawn"
                                            : "none",
                u(post.sceneCopies.load()));
            post.secondWith = post.secondWithout = 0;
        }
        if (opts.stages & kStagePost) {
            std::string tails;
            uint64_t done[DescriptorRing::kQueues];
            completed_values(done);
            AcquireSRWLockShared(&descRecordLock);
            for (const auto& h : recHeaps)
                if (h->tail) {
                    std::lock_guard<std::mutex> lock(h->ringLock);
                    tails += (tails.empty() ? "" : ", ") + std::to_string(h->ring.busy(done)) + " of " +
                             std::to_string(h->tail);
                }
            ReleaseSRWLockShared(&descRecordLock);
            logf(
                "d3d12 multiview: post: last second heap tail slots in flight %s; %llu frame(s) with the focus image "
                "held (post not whole); slice probes %llu read, %llu failed%s; %llu veil texture(s) made, %llu retired",
                tails.empty() ? "none (no grown heap)" : tails.c_str(), u(c[kPostHeld]), u(c[kSliceProbes]),
                u(c[kSliceProbeFails]),
                post.block.load() == 1   ? "; stage 1 OFF (not an NVIDIA adapter)"
                : post.block.load() == 2 ? "; stage 1 OFF (a slice probe failed)"
                                         : "",
                u(c[kVeilsMade]), u(c[kVeilsRetired]));
            static uint64_t lastViews = 0, lastViewTicks = 0, lastBarriers = 0, lastBarrierTicks = 0;
            const uint64_t v = recViews.load(), vt = recViewTicks.load(), b = recBarriers.load(),
                           bt = recBarrierTicks.load();
            logf(
                "d3d12 multiview: recording: last second %llu view(s) recorded (%.2f ms), %llu barrier(s) noted in "
                "their list's states (%.2f ms) on the game's threads",
                u(v - lastViews), ms(vt - lastViewTicks), u(b - lastBarriers), ms(bt - lastBarrierTicks));
            lastViews = v, lastViewTicks = vt, lastBarriers = b, lastBarrierTicks = bt;
        }
        AcquireSRWLockShared(&memoryLock);
        const ComPtr<IDXGIAdapter3> adapter = memoryAdapter;
        ReleaseSRWLockShared(&memoryLock);
        if (adapter) {  // (memory pressure: the rooms' second slices are VRAM the game didn't ask for)
            DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
            adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
            adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
            const uint32_t pct = opts.vramGuardPercent;
            logf(
                "d3d12 multiview: memory: the process uses %llu of %llu MB of video memory (budget), %llu MB "
                "shared; room textures %llu MB (both slices: about half of it ours); %s; %llu thing(s) of ours left "
                "out by it, %llu of the focus views' own made past it",
                u(local.CurrentUsage >> 20), u(local.Budget >> 20), u(shared.CurrentUsage >> 20),
                u(roomBytes.load() >> 20),
                !pct ? "guard OFF"
                     : ("headroom to the guard (" + std::to_string(pct) + "%) " +
                        std::to_string((static_cast<int64_t>(vram_guard_bytes(local.Budget, pct)) -
                                        static_cast<int64_t>(local.CurrentUsage)) /
                                       (1 << 20)) +
                        " MB" +
                        (vramOver.load()
                             ? " (SHEDDING: no new optional buffers of ours, those let go, until under the lower "
                               "mark; the focus views' own still made)"
                             : ""))
                           .c_str(),
                u(vramRefused.load()), u(vramPast.load()));
            static uint32_t memorySeconds = 0;
            if (memorySeconds++ % 10 == 0) logf("d3d12 multiview: memory: %s", vram_footprint().c_str());
        }
        if (opts.validate) {
            static uint64_t lastChecked = 0, lastRefused = 0, lastTicks = 0;
            const uint64_t ch = validated.load(), rf = validateRefused.load(), vt = validateTicks.load();
            logf(
                "d3d12 multiview: validate: last second %llu call(s) of ours checked (%.3f ms), %llu refused (%llu in "
                "all)",
                u(ch - lastChecked), ms(vt - lastTicks), u(rf - lastRefused), u(rf));
            lastChecked = ch, lastRefused = rf, lastTicks = vt;
        }
        if (opts.stages & kStageDlss)
            logf(
                "d3d12 multiview: dlss: last second %llu upscaler inputs traced to their room texture, %llu focus "
                "views copied out, %llu focus outputs put into slice 1 (%llu read in place of the game's output by "
                "the pass made again), %llu dropped",
                u(c[kFocusSources]), u(c[kFocusCopies]), u(c[kHandBacks]), u(c[kHandsRead]), u(c[kHandBacksDropped]));
        if (aa_auto()) aa_sites_log();
        up_second_log();
        if (opts.stages & kStagePerEye)
            logf(
                "d3d12 multiview: per eye: last second %llu per-eye draws made again into their focus view, %llu "
                "waiting for (or refused) their per-eye twin, %llu kept eye only (a UAV written); %llu per-eye twins "
                "in all, %zu KB of pipelines kept",
                u(c[kPerEyeDoubled]), u(c[kPerEyeWaiting]), u(c[kPerEyeUavKept]), u(count(kPerEyeTwins)),
                perEyeBytes.load() >> 10);
        if (opts.census) {
            census_log();
            room_census_log();
            table_census_log();
            copy_census_log();
        }
    }
}

void set_live_mask_fix(bool on) {
    liveMaskFix.store(on, std::memory_order_relaxed);  // (its line once a frame has used it: frame())
}
void set_live_block(uint32_t block) {
    const uint32_t b = live_block_of(block);
    static std::atomic<uint32_t> askedBefore{kLiveEyeBlock};
    if (askedBefore.exchange(block, std::memory_order_relaxed) != block && block != b)
        logf("d3d12 multiview: live eyes: ace_multiview_live_block=%u isn't 16, 32 or 64: 16 taken", block);
    if (liveBlock.exchange(b, std::memory_order_relaxed) != b)
        logf("d3d12 multiview: live eyes: live sizes in whole %u-pixel blocks (ace_multiview_live_block, read live)",
             b);
}
void set_live_read_fix(bool on) {
    liveReadFix.store(on, std::memory_order_relaxed);  // (its line once a frame has used it: frame())
}
void set_live_tile_fix(bool on) {
    liveTileFix.store(on, std::memory_order_relaxed);  // (its line once a frame has used it: frame())
}

}  // namespace simqvfr::mv12
