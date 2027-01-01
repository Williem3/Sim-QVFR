// Offline check of frame generation's pacing (layer/framegen.h) against a fake runtime on a virtual clock that keeps
// OpenXR's rules: its xrWaitFrame needs the previous frame begun and holds until the next slot's wake-up (a late
// caller gets the next slot it can still make); xrBeginFrame needs a wait before it; xrEndFrame needs a begin.
// Inline (every wait on the game's thread, the first spike): a game that needs 1.3 display periods a frame gets every
// other slot, the layer the ones between; one that needs 2.6 misses them; a mix; the runtime's errors; shouldRender
// false; disarmed. With the early wait (the runtime's wait for the slot between started once the game's frame is
// begun, as on the layer's worker): a CPU frame of 1.3, 1.8 and 1.9 periods still fills every slot, in order, each
// once, the generated frame begun late; past two periods display times still only move on; a failed early wait; a
// disarm with one pending (its state the game's); xrEndSession's drain. A runtime that hands back a skipped slot's
// state at once (as Pimax seemed to): without a sleep the game starts before its slot's wake-up; with one it is held
// to it, every missed slot throttled, never early. The guards' order. Then the layer's own
// xrWaitFrame with [experiment] framegen=1 in a game that isn't LMU: the runtime's wait as it is.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "layer/framegen.h"
#include "layer/framegen_d3d12.h"
#include "engine/d3d12_vectors.h"
#include "layer/framegen_warp.h"
#include "layer/ini_diff.h"
#include "engine/dlss_views_shaders.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "layer/layer.h"
#include "log.h"
#include "crash_print.h"
#include "test_util.h"

namespace simqvfr::layer {
void framegen_d3d12_selftest_cache(bool enable, unsigned& hits, unsigned& misses);
}

using namespace simqvfr::layer;

namespace {

constexpr int64_t kPeriod = 11'111'111;  // 90 Hz

// Display slot j: woken at j x P, shown at j x P + 2P.
struct VirtualRuntime {
    int64_t now = 0;
    int64_t lastSlot = -1;
    bool waited = false, begun = false;
    int violations = 0;
    int waits = 0, begins = 0, ends = 0;
    std::vector<XrTime> shown;      // the display times of every frame ended, in order
    std::vector<bool> generated;    // ... and whether the layer generated it
    int failWait = -1, failBegin = -1, failEnd = -1;  // that call (1-based) fails
    bool shouldRender = true;
    bool skippedReturnsAtCall = false;  // a wait that skips a slot returns at once (its slot's wake-up still ahead)

    // A wait called at `callTime`: its state, and when it returns (`returned`).
    XrResult wait_at(int64_t callTime, XrFrameState& s, int64_t& returned) {
        ++waits;
        if (waited)
            ++violations;  // a wait with the previous frame not begun
        if (waits == failWait) {
            returned = callTime;
            return XR_ERROR_SESSION_LOST;
        }
        int64_t j = lastSlot + 1;
        while (callTime > j * kPeriod + kPeriod / 2)  // too late for that slot's frame
            ++j;
        returned = skippedReturnsAtCall && j > lastSlot + 1 ? callTime : std::max(callTime, j * kPeriod);
        lastSlot = j;
        waited = true;
        s.predictedDisplayTime = j * kPeriod + 2 * kPeriod;
        s.predictedDisplayPeriod = kPeriod;
        s.shouldRender = shouldRender ? XR_TRUE : XR_FALSE;
        return XR_SUCCESS;
    }
    XrResult wait(XrFrameState& s) {  // on the caller's thread: it holds until the wait returns
        int64_t returned = now;
        const XrResult r = wait_at(now, s, returned);
        now = std::max(now, returned);
        return r;
    }
    // The early wait: started at `earlyStart` (off the game's thread), joined later.
    int64_t earlyStart = -1;
    int earlyStarts = 0;
    void start_early() {
        if (earlyStart >= 0)
            ++violations;  // two in flight
        if (waited)
            ++violations;  // started with a frame waited and not begun
        earlyStart = now;
        ++earlyStarts;
    }
    XrResult join_early(XrFrameState& s, int64_t& returned) {
        if (earlyStart < 0) {
            ++violations;
            return XR_ERROR_RUNTIME_FAILURE;
        }
        const XrResult r = wait_at(earlyStart, s, returned);
        earlyStart = -1;
        now = std::max(now, returned);  // the game's join holds until it returned
        return r;
    }
    XrResult begin() {
        ++begins;
        if (begins == failBegin)
            return XR_ERROR_RUNTIME_FAILURE;  // no frame begun
        if (!waited)
            ++violations;
        waited = false;
        begun = true;
        now += 100'000;  // 0.1 ms
        return XR_SUCCESS;
    }
    XrResult end(XrTime displayTime, bool gen) {
        ++ends;
        if (!begun)
            ++violations;
        begun = false;
        if (ends == failEnd)
            return XR_ERROR_LAYER_INVALID;
        shown.push_back(displayTime);
        generated.push_back(gen);
        now += 200'000;  // 0.2 ms
        return XR_SUCCESS;
    }
};

struct Run {
    VirtualRuntime rt;
    FramegenPacer pacer{[this] { return rt.now; }};
    FramegenPacer::Runtime calls;
    std::vector<FramegenPacer::Kind> kinds;
    int gameErrors = 0;
    int earlyStarts = 0;  // the game's frames begun before their slot's wake-up (display time less two periods)

    explicit Run(bool early = false) {
        calls.wait = [this](XrFrameState& s) { return rt.wait(s); };
        calls.begin = [this] { return rt.begin(); };
        calls.endGenerated = [this](XrTime t) {
            rt.now += 300'000;  // the copy
            return rt.end(t, true);
        };
        if (early) {
            calls.startWait = [this] { rt.start_early(); };
            calls.joinWait = [this](XrFrameState& s, int64_t& returned) { return rt.join_early(s, returned); };
        }
    }
    // One game frame: its xrWaitFrame through the pacer, then `beforeBeginNs` of its work, its begin, `workNs` of work,
    // its end.
    void frame(int64_t workNs, bool armed = true, int64_t beforeBeginNs = 0) {
        XrFrameState s{XR_TYPE_FRAME_STATE};
        FramegenPacer::Waited w;
        const XrResult r = pacer.wait(armed, calls, s, w);
        kinds.push_back(w.kind);
        if (XR_FAILED(r)) {
            ++gameErrors;
            return;
        }
        if (rt.now < s.predictedDisplayTime - 2 * kPeriod - 100'000)
            ++earlyStarts;
        rt.now += beforeBeginNs;
        if (XR_FAILED(rt.begin())) {
            ++gameErrors;
            return;
        }
        pacer.began(armed, calls);  // the layer's xrBeginFrame hook, after the runtime's
        rt.now += workNs;
        const XrResult e = rt.end(s.predictedDisplayTime, false);
        pacer.real_ended(e, s.predictedDisplayTime, true);
    }
    int count(FramegenPacer::Kind k) const {
        int n = 0;
        for (FramegenPacer::Kind x : kinds)
            n += x == k;
        return n;
    }
    // Every frame shown one period after the one before (no slot empty, none twice).
    bool every_slot() const {
        for (size_t i = 1; i < rt.shown.size(); ++i)
            if (rt.shown[i] - rt.shown[i - 1] != kPeriod)
                return false;
        return !rt.shown.empty();
    }
    bool alternating() const {
        for (size_t i = 1; i < rt.generated.size(); ++i)
            if (rt.generated[i] == rt.generated[i - 1])
                return false;
        return true;
    }
    // One game frame on split threads, in the order the layer's hold makes: its xrWaitFrame (the waiting thread,
    // split_wait once its slot went out), `beforeBeginNs`, its begin (split_began), `workNs`, its end on the ending
    // thread, then the slot between there (split_slot). `ended` false: its xrEndFrame doesn't come before the next
    // wait (the hold let go: split_held), and comes late, after that wait.
    std::vector<FramegenPacer::Kind> slotKinds;
    int splitEnds = 0;
    void split_frame(int64_t workNs, bool armed = true, int64_t beforeBeginNs = 0) {
        XrFrameState s{XR_TYPE_FRAME_STATE};
        FramegenPacer::Waited w;
        const XrResult r = pacer.split_wait(armed, calls, s, w);
        kinds.push_back(w.kind);
        if (XR_FAILED(r)) {
            ++gameErrors;
            return;
        }
        if (rt.now < s.predictedDisplayTime - 2 * kPeriod - 100'000)
            ++earlyStarts;
        rt.now += beforeBeginNs;
        if (XR_FAILED(rt.begin())) {
            ++gameErrors;
            return;
        }
        pacer.split_began(calls);
        rt.now += workNs;
        const XrResult e = rt.end(s.predictedDisplayTime, false);
        ++splitEnds;
        pacer.real_ended(e, s.predictedDisplayTime, s.shouldRender == XR_TRUE);
        FramegenPacer::Waited sw;
        slotKinds.push_back(pacer.split_slot(armed, calls, sw) ? sw.kind : FramegenPacer::Kind::Real);
    }
};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    install_crash_print();
    {  // The guards, in order.
        FramegenGuards g;
        check(framegen_block(g) == FramegenBlock::Off, "off when not asked for");
        g.wanted = true;
        check(framegen_block(g) == FramegenBlock::BaselineRun, "off in a baseline run");
        g.cpuSettings = true;
        check(framegen_block(g) == FramegenBlock::NoVectors, "off in a game whose mod delivers no vectors");
        g.vectors = true;
        check(framegen_block(g) == FramegenBlock::NotComposited, "off without the layer's composition");
        g.composited = true;
        g.nativeQuad = g.turbo = g.vectorXr = g.chained = g.failed = true;
        g.waitThread = 100, g.endThread = 200;  // two threads, on the D3D11 composition
        g.automaticIdle = true;
        check(framegen_block(g) == FramegenBlock::NativeQuad, "off under native quad views");
        g.nativeQuad = false;
        check(framegen_block(g) == FramegenBlock::Turbo, "off with turbo mode");
        g.turbo = false;
        check(framegen_block(g) == FramegenBlock::VectorXr, "off with VectorXR's frame generation");
        g.vectorXr = false;
        check(framegen_block(g) == FramegenBlock::Chained, "off with chained structures");
        g.chained = false;
        check(framegen_block(g) == FramegenBlock::OtherThread, "off with the wait on another thread (the D3D11 composition)");
        g.endThread = 100;
        g.automaticIdle = true;
        check(framegen_block(g) == FramegenBlock::AutomaticIdle, "idle while Automatic finds the full rate held");
        g.sweepOff = true;
        check(framegen_block(g) == FramegenBlock::SweepOff, "off for the sweep's frame generation off step");
        g.menuOff = true;
        check(framegen_block(g) == FramegenBlock::SweepOff, "the sweep's off step before the menu's Off");
        g.sweepOff = false;
        check(framegen_block(g) == FramegenBlock::MenuOff, "off live for the menu's Off (before Automatic's idle)");
        g.menuOff = false;
        g.automaticIdle = false;
        check(framegen_block(g) == FramegenBlock::Failed, "off after the generated frames failed");
        g.failed = false;
        check(framegen_block(g) == FramegenBlock::None, "armed otherwise");
        check(std::string(framegen_log_line(FramegenBlock::Turbo)) == "framegen: off (turbo mode is on)" &&
                  std::string(framegen_log_line(FramegenBlock::None)).rfind("framegen: on", 0) == 0,
              "the log lines");
    }
    {  // The game's mod's vectors (adapter.h framegen_caps): every other guard passing, they alone decide.
        FramegenGuards g;
        g.wanted = g.cpuSettings = g.composited = true;
        check(framegen_block(g) == FramegenBlock::NoVectors, "off when the game's mod delivers no vectors");
        check(std::string(framegen_log_line(FramegenBlock::NoVectors)) ==
                  "framegen: off (this game's mod delivers no motion vectors yet)",
              "the no-vectors log line");
        g.vectors = true;
        check(framegen_block(g) == FramegenBlock::None, "armed once the game's mod delivers vectors");
    }
    {  // The threads (framegen_threads): one thread as always; ACE's D3D12 composition on two threads split; else blocked.
        using T = FramegenThreads;
        check(framegen_threads(100, 0, true).threads == T::Same && framegen_threads(100, 0, true).block == FramegenBlock::None,
              "threads: no frame ended yet: the same thread assumed");
        check(framegen_threads(100, 100, false).threads == T::Same &&
                  framegen_threads(100, 100, false).block == FramegenBlock::None,
              "threads: LMU (the D3D11 composition, one thread): the same thread, unchanged");
        check(framegen_threads(54904, 54508, true).threads == T::Split &&
                  framegen_threads(54904, 54508, true).block == FramegenBlock::None,
              "threads: ACE (its D3D12 composition, waits on 54904, ends on 54508): split threads");
        check(framegen_threads(54904, 54508, false).block == FramegenBlock::OtherThread,
              "threads: the D3D11 composition on two threads: still blocked (its copy is on the waiting thread)");
        check(std::string(framegen_log_line(FramegenBlock::OtherThread)).find("ending thread") != std::string::npos,
              "threads: the off line says why");
        // Through the guards: ACE's facts (its D3D12 composition, vectors, two threads) armed, Fixed 2x and Automatic
        // alike; Automatic's full rate idles there as on one thread; the D3D11 composition on two threads stays
        // OtherThread; one thread armed as before.
        FramegenGuards g;
        g.wanted = g.cpuSettings = g.vectors = g.composedD3D12 = true;
        g.waitThread = 54904, g.endThread = 54508;
        check(framegen_block(g) == FramegenBlock::None, "guards: ACE on split threads armed (Fixed 2x)");
        g.automatic = true;
        check(framegen_block(g) == FramegenBlock::None, "guards: ACE on split threads armed with Automatic at 2x");
        g.automaticIdle = true;
        check(framegen_block(g) == FramegenBlock::AutomaticIdle,
              "guards: ACE on split threads, Automatic at the full rate: idle (the live disarm, as the sweep's off step)");
        g.sweepOff = true;
        check(framegen_block(g) == FramegenBlock::SweepOff, "guards: the sweep's off step still first");
        g.sweepOff = g.automaticIdle = g.automatic = false;
        g.chained = true;
        check(framegen_block(g) == FramegenBlock::Chained, "guards: the guards before the threads' still first");
        g.chained = false;
        g.composedD3D12 = false;
        g.composited = true;
        check(framegen_block(g) == FramegenBlock::OtherThread, "guards: the D3D11 composition on two threads: OtherThread");
        g.endThread = 54904;
        check(framegen_block(g) == FramegenBlock::None, "guards: the D3D11 composition on one thread: armed as before");
    }
    {  // Split threads, a game at 1.3 periods (wait on one thread, end on the other): every slot filled on the ending
       // thread, the runtime's order kept, the game's own wait after each generated slot.
        for (const bool early : {true, false}) {
            Run run(early);
            for (int i = 0; i < 200; ++i)
                run.split_frame(kPeriod * 13 / 10);
            const FramegenPacer::Stats& s = run.pacer.stats();
            const std::string at = early ? "split, early wait, 1.3 periods: " : "split, inline wait, 1.3 periods: ";
            check(run.rt.violations == 0 && run.gameErrors == 0, (at + "the runtime's order kept, no errors").c_str());
            check(s.generated == 200 && s.splitSlots == 200 && s.splitHandoffs == 0 && s.missed == 0,
                  (at + "a slot generated after every real frame, on the ending thread").c_str());
            check(run.every_slot() && run.alternating(), (at + "every slot filled once, in order, alternating").c_str());
            check(s.intervals == 199 && s.intervalNs / static_cast<int64_t>(s.intervals) == 2 * kPeriod,
                  (at + "the game's frame interval is two periods").c_str());
            check(s.early == (early ? 200u : 0u) && s.splitNoSlot == 0 && s.splitUnowed == 0,
                  (at + "the slot's wait early only with the worker; nothing out of order").c_str());
            check(run.earlyStarts == 0, (at + "no game frame starts before its slot's wake-up").c_str());
        }
    }
    {  // Split threads at 1.8 and 1.9 periods: the early wait still fills every slot; inline only misses them all.
        for (const int tenths : {18, 19}) {
            Run run(true);
            for (int i = 0; i < 100; ++i)
                run.split_frame(kPeriod * tenths / 10);
            const FramegenPacer::Stats& s = run.pacer.stats();
            const std::string at = "split, " + std::to_string(tenths) + " tenths: ";
            check(run.rt.violations == 0 && run.gameErrors == 0 && s.generated == 100 && s.missed == 0 &&
                      run.every_slot() && run.alternating(),
                  (at + "every slot filled with the early wait, the order kept").c_str());
        }
        Run run;
        for (int i = 0; i < 50; ++i)
            run.split_frame(kPeriod * 18 / 10);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0 && s.generated == 0 && s.missed == 50 &&
                  s.splitHandoffs == 50 && run.count(FramegenPacer::Kind::Missed) == 49,
              "split, inline only, 1.8 periods: every slot missed, its state handed to the game's next wait");
    }
    {  // Split threads, 2.6 periods: every slot missed, each state handed over; display times only move on.
        Run run(true);
        for (int i = 0; i < 100; ++i)
            run.split_frame(i % 7 == 3 ? kPeriod * 26 / 10 : kPeriod * 13 / 10);
        bool increasing = true;
        for (size_t i = 1; i < run.rt.shown.size(); ++i)
            increasing &= run.rt.shown[i] > run.rt.shown[i - 1];
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0 && increasing && s.generated + s.missed == 100 &&
                  s.splitHandoffs == s.missed,
              "split, some frames past two periods: the order kept, display times only move on, misses handed over");
    }
    {  // Split threads, late-frame cover (ACE on Pimax: skippedReturnsAtCall = true): a 1.6-period spike generates a
       // cover frame on the ending thread instead of missing and starving the next frame to one period.
        Run run(true);
        run.rt.skippedReturnsAtCall = true;
        run.pacer.cover = true;
        for (int i = 0; i < 200; ++i)
            run.split_frame(kPeriod * 3 / 10, true, i >= 10 && i % 10 == 5 ? kPeriod * 16 / 10 : 0);
        const FramegenPacer::Stats& s = run.pacer.stats();
        bool increasing = true;
        for (size_t i = 1; i < run.rt.shown.size(); ++i)
            increasing &= run.rt.shown[i] > run.rt.shown[i - 1];
        check(run.rt.violations == 0 && run.gameErrors == 0 && increasing,
              "split cover: the runtime's order kept, no errors, display times only move on");
        check(s.missed == 0 && s.covered >= 15 && s.generated == 200 && s.splitHandoffs == 0,
              "split cover: every refresh-late frame covered on the ending thread, zero missed slots");
    }
    {  // Split threads, a stall past kCoverPeriods (3.6 periods): still missed and handed over, never covered.
        Run run(false);
        run.pacer.cover = true;
        for (int i = 0; i < 50; ++i)
            run.split_frame(i % 10 == 5 ? kPeriod * 36 / 10 : kPeriod * 13 / 10);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0 && s.covered == 0 && s.missed == 5 && s.splitHandoffs == 5,
              "split cover: a stall past 2.5 periods still misses and hands over");
    }
    {  // Split threads, a runtime that hands a skipped slot's state back at once: the game held to its wake-up on its
       // own thread (split_wait), not the ending thread.
        Run run(true);
        run.rt.skippedReturnsAtCall = true;
        int64_t slept = 0;
        run.calls.sleepUntil = [&run, &slept](int64_t until) {
            slept += std::max<int64_t>(0, until - run.rt.now);
            run.rt.now = std::max(run.rt.now, until);
        };
        for (int i = 0; i < 200; ++i)
            run.split_frame(kPeriod * 3 / 10, true, i >= 10 && i % 10 == 5 ? kPeriod * 16 / 10 : 0);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0 && s.missed >= 15 && s.throttled == s.missed && slept > 0 &&
                  run.earlyStarts == 0,
              "split, skipped slots returned at once: every miss held to its wake-up on the game's thread");
    }
    {  // Split threads: shouldRender false, a failed slot wait, disarmed, the generated frame refused.
        Run run(true);
        run.split_frame(kPeriod);
        run.rt.shouldRender = false;
        run.split_frame(kPeriod);
        run.rt.shouldRender = true;
        run.split_frame(kPeriod);
        run.split_frame(kPeriod);
        check(run.rt.violations == 0 && run.gameErrors == 0 && run.kinds[1] == FramegenPacer::Kind::Real &&
                  run.kinds[2] == FramegenPacer::Kind::Real && run.slotKinds[1] == FramegenPacer::Kind::Real &&
                  run.slotKinds[2] == FramegenPacer::Kind::Generated,
              "split, shouldRender false: no slot owed for it, generated again after");

        Run fail(false);
        fail.rt.failWait = 2;  // the first slot's wait (1 the game's)
        for (int i = 0; i < 3; ++i)
            fail.split_frame(kPeriod * 13 / 10);
        check(fail.rt.violations == 0 && fail.gameErrors == 0 && fail.slotKinds[0] == FramegenPacer::Kind::PassThrough &&
                  fail.kinds[1] == FramegenPacer::Kind::Real && fail.slotKinds[2] == FramegenPacer::Kind::Generated,
              "split, the slot's wait failed: the game's next wait its own, then generated again");

        Run off(true);
        off.split_frame(kPeriod * 13 / 10);
        off.split_frame(kPeriod * 13 / 10, false);  // disarmed at its wait: its frame owes no slot
        off.split_frame(kPeriod * 13 / 10);
        check(off.rt.violations == 0 && off.gameErrors == 0 && off.slotKinds[1] == FramegenPacer::Kind::Real &&
                  off.slotKinds[2] == FramegenPacer::Kind::Generated && off.pacer.stats().generated == 2,
              "split, disarmed: no slot for that frame, the runtime's own waits, then generated again");

        Run refused(true);
        refused.calls.endGenerated = [&refused](XrTime t) {
            refused.rt.end(t, true);
            return XR_ERROR_LAYER_INVALID;
        };
        for (int i = 0; i < 6; ++i)
            refused.split_frame(kPeriod * 13 / 10);
        check(refused.pacer.gave_up() && refused.pacer.stats().failed == FramegenPacer::kFailLimit &&
                  refused.rt.violations == 0 && refused.pacer.stats().splitNoSlot == 6u - FramegenPacer::kFailLimit,
              "split, the generated frame refused three times: off for the session, the order kept");
    }
    {  // Split threads, the hold let go (the game's xrEndFrame not in time): the early wait's state the game's, the
       // late xrEndFrame then makes no slot (counted out of order), and the next frame generates again.
        Run run(true);
        run.split_frame(kPeriod * 13 / 10);  // generated
        XrFrameState s{XR_TYPE_FRAME_STATE};
        FramegenPacer::Waited w;
        check(XR_SUCCEEDED(run.pacer.split_wait(true, run.calls, s, w)) && run.pacer.owed(), "let go: a frame handed out owes");
        run.rt.begin();
        run.pacer.split_began(run.calls);
        check(run.pacer.pending(), "let go: the slot's early wait started at the frame's begin");
        run.pacer.split_held(150'000'000, true);  // the hold's limit, no xrEndFrame
        check(!run.pacer.owed() && run.pacer.stats().splitLetGo == 1, "let go: the slot forgotten");
        // Its xrEndFrame comes only after the game's next wait in this case: the game's next wait joins the early wait.
        XrFrameState s2{XR_TYPE_FRAME_STATE};
        FramegenPacer::Waited w2;
        run.rt.now += kPeriod;
        const XrResult r2 = run.pacer.split_wait(true, run.calls, s2, w2);
        check(XR_SUCCEEDED(r2) && w2.kind == FramegenPacer::Kind::Joined && !run.pacer.pending() && run.pacer.owed(),
              "let go: the game's next wait joins the early wait (no second wait in flight), its frame owes");
        run.rt.end(s.predictedDisplayTime, false);  // the late xrEndFrame (the virtual runtime: before the next begin)
        run.pacer.real_ended(XR_SUCCESS, s.predictedDisplayTime, true);
        FramegenPacer::Waited sw;
        check(!run.pacer.split_slot(true, run.calls, sw) && run.pacer.stats().splitUnowed == 1 && run.pacer.owed(),
              "let go: that frame's late xrEndFrame makes no slot (out of order), the next frame's slot still owed");
        run.rt.begin();
        run.pacer.split_began(run.calls);
        run.rt.now += kPeriod * 13 / 10;
        run.rt.end(s2.predictedDisplayTime, false);
        run.pacer.real_ended(XR_SUCCESS, s2.predictedDisplayTime, true);
        check(run.pacer.split_slot(true, run.calls, sw) && sw.kind == FramegenPacer::Kind::Generated &&
                  run.rt.violations == 0,
              "let go: the next frame generates again, the order kept");
    }
    {  // Split threads at xrEndSession: drain() forgets the owed slot and a handover, joins an early wait.
        Run run(true);
        run.split_frame(kPeriod * 13 / 10);
        XrFrameState s{XR_TYPE_FRAME_STATE};
        FramegenPacer::Waited w;
        run.pacer.split_wait(true, run.calls, s, w);
        run.rt.begin();
        run.pacer.split_began(run.calls);
        check(run.pacer.owed() && run.pacer.pending(), "split drain: owed, an early wait pending");
        check(run.pacer.drain(run.calls) && !run.pacer.owed() && !run.pacer.pending() && !run.pacer.handoff(),
              "split drain: all forgotten, the early wait joined");
    }
    {  // ACE's D3D12 composition (replay compose, the D3D11On12 backend ready): composed by the layer too, its own fact.
        FramegenGuards g;
        g.wanted = g.cpuSettings = g.vectors = true;
        check(framegen_block(g) == FramegenBlock::NotComposited, "neither composition: off");
        g.composedD3D12 = true;
        check(framegen_block(g) == FramegenBlock::None, "the D3D12 composition alone arms it");
        g.chained = true;
        check(framegen_block(g) == FramegenBlock::Chained, "the D3D12 composition keeps the guards after it");
        g.chained = false;
        g.vectors = false;
        check(framegen_block(g) == FramegenBlock::NoVectors, "the D3D12 composition: still no vectors, still off");
        check(std::string(framegen_d3d12_log_line()).rfind("framegen: on", 0) == 0, "the D3D12 case's own log line");
        // Without a D3D12 session (no device bound: a test, a D3D11 game) the backend isn't there, whatever replay compose.
        experiment.replayCompose = true;
        check(!framegen_d3d12_composited() && !framegen_d3d12_active() && framegen_d3d12_device() == nullptr,
              "no D3D12 session: no D3D11On12 backend, not composed");
        experiment.replayCompose = false;
        check(!framegen_d3d12_composited(), "replay compose off: not composed on D3D12");
    }
    {  // A game at 1.3 periods a frame: every other slot the game's, the ones between generated.
        Run run;
        for (int i = 0; i < 200; ++i)
            run.frame(kPeriod * 13 / 10);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0, "1.3 periods: the runtime saw wait, begin, end in order");
        check(run.gameErrors == 0, "1.3 periods: no error reached the game");
        check(run.kinds[0] == FramegenPacer::Kind::Real, "the first wait is the runtime's own (nothing kept yet)");
        check(run.count(FramegenPacer::Kind::Generated) == 199 && s.generated == 199 && s.missed == 0,
              "1.3 periods: a slot generated after every real frame");
        check(run.every_slot(), "1.3 periods: every display slot filled once, in order");
        check(run.alternating(), "1.3 periods: real and generated frames alternate");
        check(run.rt.waits == 2 * 200 - 1 && run.rt.ends == 2 * 200 - 1, "two runtime frames per game frame");
        check(s.real == 200 && s.intervals == 199 && s.intervalNs / static_cast<int64_t>(s.intervals) == 2 * kPeriod,
              "the game's frame interval is two periods");
        check(s.secondWaitNs > 0, "the game's own wait measured");
    }
    {  // A game at 2.6 periods: too slow for the slot after it, nothing generated, nothing missing.
        Run run;
        for (int i = 0; i < 100; ++i)
            run.frame(kPeriod * 26 / 10);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0, "2.6 periods: the runtime's order kept, no errors");
        check(s.generated == 0 && s.missed == 99, "2.6 periods: every slot after a real frame missed, none generated");
        check(run.rt.ends == 100, "2.6 periods: the game's frames only");
    }
    {  // A mix: one slow frame now and then.
        Run run;
        for (int i = 0; i < 100; ++i)
            run.frame(i % 10 == 5 ? kPeriod * 26 / 10 : kPeriod * 13 / 10);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0, "mixed: the runtime's order kept, no errors");
        check(s.missed == 10 && s.generated == 89, "mixed: each slow frame misses one slot, the rest generated");
        bool increasing = true;
        for (size_t i = 1; i < run.rt.shown.size(); ++i)
            increasing &= run.rt.shown[i] > run.rt.shown[i - 1];
        check(increasing, "mixed: display times only move on");
    }
    {  // Late-frame cover: the runtime that hands a skipped slot's state back at once (the missed slots of the run
       // below, two periods past the kept frame's): each of those slots generated from the kept frame too.
        Run run(true);
        run.rt.skippedReturnsAtCall = true;
        run.pacer.cover = true;
        for (int i = 0; i < 200; ++i)
            run.frame(kPeriod * 3 / 10, true, i >= 10 && i % 10 == 5 ? kPeriod * 16 / 10 : 0);
        const FramegenPacer::Stats& s = run.pacer.stats();
        bool increasing = true;
        for (size_t i = 1; i < run.rt.shown.size(); ++i)
            increasing &= run.rt.shown[i] > run.rt.shown[i - 1];
        std::printf("     cover: missed %llu, covered %llu, generated %llu\n", static_cast<unsigned long long>(s.missed),
                    static_cast<unsigned long long>(s.covered), static_cast<unsigned long long>(s.generated));
        check(run.rt.violations == 0 && run.gameErrors == 0 && increasing,
              "cover: the runtime's order kept, no errors, display times only move on");
        check(s.missed == 0 && s.covered >= 15 && s.generated == 199,
              "cover: each late frame's next slot generated from it (covered), none missed");
    }
    {  // A stall (3.6 periods): past kCoverPeriods, the state the game's as before (missed, not covered).
        Run run;
        run.pacer.cover = true;
        for (int i = 0; i < 50; ++i)
            run.frame(i % 10 == 5 ? kPeriod * 36 / 10 : kPeriod * 13 / 10);
        const FramegenPacer::Stats& s = run.pacer.stats();
        check(run.rt.violations == 0 && run.gameErrors == 0 && s.covered == 0 && s.missed == 5,
              "cover: a stall past 2.5 periods left to the game (missed)");
    }
    {  // The cover's fraction: the slot's time past N over the game's step, held to 0.5-1.
        check(close_to(warp_fraction_cover(27'777'778, 27'777'778), 1.0, 1e-6) &&
                  close_to(warp_fraction_cover(27'777'778, 41'666'667), 0.6667, 1e-3) &&
                  close_to(warp_fraction_cover(27'777'778, 100'000'000), 0.5, 1e-6) &&
                  close_to(warp_fraction_cover(0, 1), 0.75, 1e-6),
              "the cover's fraction: past N over the game's step, held to 0.5-1");
    }
    {  // The runtime's first wait fails: the error to the game; the next frame waits again.
        Run run;
        run.rt.failWait = 4;  // wait 1 real, 2 the slot between, 3 the game's, 4 the next slot between
        for (int i = 0; i < 4; ++i)
            run.frame(kPeriod * 13 / 10);
        check(run.gameErrors == 1 && run.rt.violations == 0, "a failed wait: its error the game's, the order kept");
        check(run.kinds[2] == FramegenPacer::Kind::PassThrough && run.kinds[3] == FramegenPacer::Kind::Real,
              "after a failed wait the next is the runtime's own (nothing kept)");
    }
    {  // The runtime's begin fails for the slot between: the game gets its wait and begins that frame itself.
        Run run;
        run.rt.failBegin = 2;
        for (int i = 0; i < 4; ++i)
            run.frame(kPeriod * 13 / 10);
        check(run.gameErrors == 0 && run.rt.violations == 0, "a failed begin: no error, the order kept");
        // (The game began its frame early, a slot before it would have: the next one misses, the one after generates.)
        check(run.kinds[1] == FramegenPacer::Kind::PassThrough && run.kinds[3] == FramegenPacer::Kind::Generated,
              "a failed begin passes the wait through, later slots generated again");
    }
    {  // The generated frame's xrEndFrame fails three times in a row: off for the session; reset() arms it again.
        Run run;
        run.calls.endGenerated = [&run](XrTime t) {
            run.rt.end(t, true);
            return XR_ERROR_LAYER_INVALID;
        };
        for (int i = 0; i < 8; ++i)
            run.frame(kPeriod * 13 / 10);
        check(run.pacer.gave_up() && run.pacer.stats().failed == FramegenPacer::kFailLimit, "off after three failures");
        check(run.count(FramegenPacer::Kind::Real) == 8 - FramegenPacer::kFailLimit && run.rt.violations == 0,
              "then the runtime's own waits, the order kept");
        run.pacer.reset();
        check(!run.pacer.gave_up(), "a new session arms it again");
    }
    {  // shouldRender false: the runtime's state passed through.
        Run run;
        run.frame(kPeriod);
        run.rt.shouldRender = false;
        run.frame(kPeriod);
        check(run.kinds[1] == FramegenPacer::Kind::PassThrough && run.rt.violations == 0,
              "shouldRender false: passed through");
    }
    {  // Disarmed: the runtime's own waits, the kept frame dropped; armed again, a real frame first.
        Run run;
        run.frame(kPeriod * 13 / 10);
        run.frame(kPeriod * 13 / 10, false);
        check(run.kinds[1] == FramegenPacer::Kind::Real, "disarmed: the runtime's wait");
        run.pacer.drop();
        run.frame(kPeriod * 13 / 10);
        check(run.kinds[2] == FramegenPacer::Kind::Real, "dropped: nothing to show, a real wait");
        run.frame(kPeriod * 13 / 10);
        check(run.kinds[3] == FramegenPacer::Kind::Generated && run.rt.violations == 0, "then generated again");
    }
    {  // The early wait: a CPU frame of 1.3, 1.8 and 1.9 periods still fills every slot (the generated one begun late).
        for (const int tenths : {13, 18, 19}) {
            Run run(true);
            const int64_t work = kPeriod * tenths / 10;
            for (int i = 0; i < 200; ++i)
                run.frame(work);
            const FramegenPacer::Stats& s = run.pacer.stats();
            const std::string at = std::to_string(tenths) + " tenths of a period: ";
            check(run.rt.violations == 0 && run.gameErrors == 0, (at + "the runtime's order kept, no errors").c_str());
            check(s.generated == 199 && s.missed == 0 && s.early == 199,
                  (at + "a slot generated after every real frame, from the early wait").c_str());
            check(run.every_slot() && run.alternating(), (at + "every slot filled once, in order, alternating").c_str());
            check(s.intervals == 199 && s.intervalNs / static_cast<int64_t>(s.intervals) == 2 * kPeriod,
                  (at + "the game's frame interval is two periods").c_str());
            if (tenths > 10)
                check(s.lateMaxNs >= work - kPeriod - 1'000'000,
                      (at + "the generated frame begun late, after the game's frame").c_str());
        }
    }
    {  // The early wait inline-only before: 1.8 periods without it misses every slot (the first spike's limit).
        Run run;
        for (int i = 0; i < 50; ++i)
            run.frame(kPeriod * 18 / 10);
        check(run.pacer.stats().generated == 0 && run.pacer.stats().missed == 49,
              "inline only, 1.8 periods: every slot between missed (why the wait starts early)");
    }
    {  // The early wait, past two periods: the order kept, display times only move on.
        Run run(true);
        for (int i = 0; i < 100; ++i)
            run.frame(i % 7 == 3 ? kPeriod * 26 / 10 : kPeriod * 15 / 10);
        bool increasing = true;
        for (size_t i = 1; i < run.rt.shown.size(); ++i)
            increasing &= run.rt.shown[i] > run.rt.shown[i - 1];
        check(run.rt.violations == 0 && run.gameErrors == 0 && increasing,
              "early, some frames past two periods: the order kept, display times only move on");
    }
    {  // A failed early wait: its error the game's; the next wait the game's own; then early again.
        Run run(true);
        run.rt.failWait = 3;  // 1 the first (inline, real), 2 early (generated), ... 3 the game's second wait
        for (int i = 0; i < 6; ++i)
            run.frame(kPeriod * 13 / 10);
        check(run.rt.violations == 0, "early, a failed wait: the order kept");
        check(run.gameErrors == 1, "early, a failed wait: one error to the game");
        check(run.kinds.back() == FramegenPacer::Kind::Generated, "early, a failed wait: generated again after it");
    }
    {  // Disarmed with an early wait pending: its state is the game's (Joined); xrEndSession drains one.
        Run run(true);
        run.frame(kPeriod * 13 / 10);
        run.frame(kPeriod * 13 / 10);
        check(run.pacer.pending(), "early: a wait pending after the game's begin");
        run.frame(kPeriod * 13 / 10, false);
        check(run.kinds[2] == FramegenPacer::Kind::Joined && run.rt.violations == 0 && !run.pacer.pending(),
              "disarmed: the pending wait's state the game's, the order kept, no new early wait");
        run.frame(kPeriod * 13 / 10);  // armed again: the kept frame generated inline, then early from its begin
        check(run.pacer.pending(), "armed again: early from the next begin");
        check(run.pacer.drain(run.calls) && !run.pacer.pending() && !run.pacer.kept(), "xrEndSession: drained");
        check(run.rt.earlyStart < 0 && run.rt.violations == 0, "drained: nothing in flight");
    }
    {  // A runtime that hands a skipped slot's state back at once: the game held to that slot's wake-up.
        for (const bool sleeps : {false, true}) {
            Run run(true);
            run.rt.skippedReturnsAtCall = true;
            if (sleeps)
                run.calls.sleepUntil = [&run](int64_t until) { run.rt.now = std::max(run.rt.now, until); };
            for (int i = 0; i < 200; ++i)  // now and then 1.6 periods of work before xrBeginFrame: the early wait late
                run.frame(kPeriod * 3 / 10, true, i >= 10 && i % 10 == 5 ? kPeriod * 16 / 10 : 0);
            const FramegenPacer::Stats& s = run.pacer.stats();
            const char* const side = sleeps ? "held: " : "not held: ";
            check(run.rt.violations == 0 && run.gameErrors == 0 && s.missed >= 15,
                  (std::string(side) + "the runtime's order kept, the late early waits missed").c_str());
            if (sleeps)
                check(run.earlyStarts == 0 && s.throttled == s.missed && s.throttledNs > 0,
                      "held: every missed slot throttled, no game frame starts before its slot's wake-up");
            else
                check(run.earlyStarts >= 15 && s.throttled == 0,
                      "not held: the game starts before its slot's wake-up after each miss (what the run showed)");
        }
    }
    {  // The lead: no estimate before 8 waits that held, then the runtime's display time less its wake-up.
        Run run(true);
        check(run.pacer.lead() == 0, "no lead before any wait");
        for (int i = 0; i < 20; ++i)
            run.frame(kPeriod * 13 / 10);
        check(run.pacer.lead() == 2 * kPeriod, "the lead is the fake runtime's two periods");
    }
    {  // The warp's motion map (framegen_warp.h): the outer view's vectors through the compositor's mapping.
        WarpGeometry g;
        const float tan[4] = {-1.2f, 0.9f, 1.0f, -1.0f};  // a canted eye: left, right, up, down
        std::memcpy(g.outTan, tan, sizeof(tan));
        std::memcpy(g.outerTan, tan, sizeof(tan));
        g.outW = 2000, g.outH = 1800, g.vecW = 1000, g.vecH = 900;
        const Vec2 uv = warp_outer_uv(g, 500, 450);
        check(close_to(uv.x, 0.25, 1e-5) && close_to(uv.y, 0.25, 1e-5), "the same FOV: the output's place is the outer view's");
        const Vec2 k = warp_vector_scale(g);
        check(close_to(k.x, 2.0, 1e-5) && close_to(k.y, 2.0, 1e-5), "the outer view at half the pixels: its vectors twice as long");
        // An output wider than the outer view (the helmet's uncropped eye): its edge beyond the outer view's uv.
        WarpGeometry wide = g;
        wide.outTan[0] = -1.5f;
        check(warp_outer_uv(wide, 0, 900).x < 0, "an output wider than the outer view: no vectors beyond it");
        const float tanOuter[4] = {-0.6f, 0.45f, 0.5f, -0.5f};  // the outer view half the output's tangents
        WarpGeometry half = g;
        std::memcpy(half.outerTan, tanOuter, sizeof(tanOuter));
        const Vec2 kh = warp_vector_scale(half);
        check(close_to(kh.x, 1.0, 1e-5) && close_to(kh.y, 1.0, 1e-5), "its pixels per tangent against the output's");
    }
    {  // The push: half a game frame on, against the vectors (towards the frame before), at most the limit.
        const Vec2 f = warp_push({10, -4}, 0);
        check(close_to(f.x, -5, 1e-6) && close_to(f.y, 2, 1e-6), "half a frame on: minus half the vector");
        const Vec2 limited = warp_push({100, 0}, 20);
        check(close_to(limited.x, -20, 1e-4) && close_to(limited.y, 0, 1e-6), "the push clamped to the limit");
        const WarpThresholds off = warp_thresholds(0), full = warp_thresholds(100), def = warp_thresholds(90);
        check(!off.on && full.on && def.on && full.residualPx < def.residualPx && def.motionPx < 48 &&
                  full.depthRatio < def.depthRatio,
              "suppression 0 off; stronger, tighter thresholds");
    }
    {  // The gather on a car moving right 12 px a frame (6 at half a frame) over a still, far background.
        const auto in_car = [](Vec2 p) { return p.x >= 40 && p.x < 60; };
        const auto push = [&](Vec2 p) { return in_car(p) ? Vec2{6, 0} : Vec2{0, 0}; };
        const auto distance = [&](Vec2 p) { return in_car(p) ? 5.0f : 100.0f; };
        const WarpThresholds t = warp_thresholds(90);
        const WarpSample bg = warp_gather({30, 10}, push, distance, t);
        check(close_to(bg.from.x, 30, 1e-6) && !bg.moved && !bg.suppressed, "the background stays");
        const WarpSample car = warp_gather({50, 10}, push, distance, t);
        check(close_to(car.from.x, 44, 1e-6) && car.moved && !car.suppressed && car.residual < 1e-4,
              "the car read 6 px back: it moved on half a frame");
        // Past its old front edge the gather from q finds the still background (a gather's known gap: the car's
        // leading 6 px show what was there in frame N, as a plain copy would).
        const WarpSample front = warp_gather({63, 10}, push, distance, t);
        check(close_to(front.from.x, 63, 1e-6) && !front.suppressed, "past the car's old front edge: frame N's pixel");
        const WarpSample uncovered = warp_gather({42, 10}, push, distance, t);
        check(uncovered.suppressed && close_to(uncovered.from.x, 42, 1e-6),
              "what the car uncovered: suppressed, the unwarped pixel");
        const WarpSample loose = warp_gather({42, 10}, push, distance, warp_thresholds(0));
        check(!loose.suppressed, "suppression off: the gather's pixel whatever it is");
    }
    {  // A still pixel stays at once (the shader's early way out): the same as the gather from it would. (A push of half
       // kWarpStill: under it, whatever the threshold is.)
        const auto push = [](Vec2 p) { return p.x < 10 ? Vec2{0.5f * kWarpStill, 0} : Vec2{8, 0}; };
        const auto distance = [](Vec2) { return 10.0f; };
        const WarpSample s = warp_gather({5, 0}, push, distance, warp_thresholds(90));
        check(close_to(s.from.x, 5, 1e-6) && !s.moved && !s.suppressed, "a still pixel is frame N's own");
    }
    {  // The disocclusion test: the gather settles on a far pixel moving otherwise than q's near surface.
        // A near object over [50, 60) moving left 20 px a frame (push -10); everything else far, moving right (push 15).
        const auto in_near = [](Vec2 p) { return p.x >= 50 && p.x < 60; };
        const auto push = [&](Vec2 p) { return in_near(p) ? Vec2{-10, 0} : Vec2{15, 0}; };
        const auto distance = [&](Vec2 p) { return in_near(p) ? 3.0f : 200.0f; };
        const WarpSample s = warp_gather({55, 0}, push, distance, warp_thresholds(90));
        check(s.suppressed && s.residual < 1e-4 && close_to(s.from.x, 55, 1e-6),
              "settled on a far pixel of another motion than q's near one: disoccluded, suppressed");
        const WarpSample kept = warp_gather({55, 0}, push, distance, warp_thresholds(0));
        check(!kept.suppressed && close_to(kept.from.x, 40, 1e-6), "suppression off: the far pixel read");
        // Background-preferred disocclusion (framegen_disocclusion_bg=1): keeps the farther background pixel read(p)
        // instead of blending back to read(q) (ghosting the departed foreground).
        const WarpSample bgFill = warp_gather({55, 0}, push, distance, warp_thresholds(90), true);
        check(!bgFill.suppressed && close_to(bgFill.from.x, 40, 1e-6) && bgFill.blend < 0.01f,
              "disocclusionBg: settled far background kept instead of ghosting foreground q");
        // Unsettled same-depth gather still suppresses back to q even with disocclusionBg=true.
        const WarpThresholds t90 = warp_thresholds(90);
        check(warp_blend(t90.residualPx * 2.0f, 0.0f, 1.0f, t90, true) == 1.0f &&
                  warp_blend(0.0f, t90.motionPx * 2.0f, t90.depthRatio * 2.0f, t90, true) == 0.0f,
              "disocclusionBg: unsettled same-depth still blends to q, disoccluded far background keeps p");
    }
    {  // 5-sample median for gameInterval + mod frameTimeMs override (warp_game_interval_ns).
        WarpIntervalMedian m;
        check(m.median() == 0, "interval median: empty is 0");
        m.push(22'222'222);
        m.push(22'222'222);
        m.push(65'000'000);  // single-frame hitch rejected by median
        m.push(22'222'222);
        m.push(22'222'222);
        check(m.median() == 22'222'222, "interval median: single-frame spike rejected");
        m.push(500'000'000);  // > 250 ms stall ignored
        check(m.median() == 22'222'222, "interval median: long stall ignored");
        check(warp_game_interval_ns(16.5f, 22'222'222) == 16'500'000,
              "game interval: valid mod frameTimeMs overrides beginNs median");
        check(warp_game_interval_ns(0.0f, 22'222'222) == 22'222'222 &&
                  warp_game_interval_ns(200.0f, 22'222'222) == 22'222'222,
              "game interval: 0 or out-of-range mod frameTimeMs falls back to median");
    }
    {  // Native D3D12 warp selftest: kWarpShader entry points compile and PSR barrier logic skips redundant transitions.
        check(framegen_d3d12_native_selftest(), "D3D12 native warp: shaders compile and barrier logic passes");
    }
    {  // The shaders compile (the warp's, and frame generation's vectors in engine/dlss_views_shaders.h).
        const auto compiles = [](const char* source, size_t size, const char* entry, const char* profile) {
            ID3DBlob* code = nullptr;
            ID3DBlob* errors = nullptr;
            const bool ok = SUCCEEDED(D3DCompile(source, size, "check", nullptr, nullptr, entry, profile, 0, 0, &code, &errors));
            if (!ok && errors)
                std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
            if (code)
                code->Release();
            if (errors)
                errors->Release();
            return ok;
        };
        check(compiles(kWarpShader, sizeof(kWarpShader) - 1, "vs", "vs_5_0") &&
                  compiles(kWarpShader, sizeof(kWarpShader) - 1, "ps", "ps_5_0") &&
                  compiles(kWarpShader, sizeof(kWarpShader) - 1, "push_ps", "ps_5_0") &&
                  compiles(kWarpShader, sizeof(kWarpShader) - 1, "luma_ps", "ps_5_0") &&
                  compiles(kWarpShader, sizeof(kWarpShader) - 1, "copy_ps", "ps_5_0") &&
                  compiles(kWarpShader, sizeof(kWarpShader) - 1, "diag_ps", "ps_5_0"),
              "the warp's shaders compile (the glitch capture's diag_ps too)");
        check(compiles(simqvfr::kFramegenVectorsShader, sizeof(simqvfr::kFramegenVectorsShader) - 1, "ps", "ps_5_0"),
              "frame generation's vectors' shader compiles");
    }
    {  // Automatic's CPU need by the game's threads (framegen_cpu_need).
        check(framegen_cpu_need(false, 22'000'000, 15'000'000, 4'000'000, 9'000'000) == 7'000'000 &&
                  framegen_cpu_need(false, 10'000'000, 15'000'000, 0, 0) == 0,
              "need: one thread: the interval less the wait's hold (never negative)");
        check(framegen_cpu_need(true, 27'800'000, 1'000'000, 4'000'000, 9'000'000) == 9'000'000 &&
                  framegen_cpu_need(true, 27'800'000, 1'000'000, 12'000'000, 9'000'000) == 12'000'000,
              "need: split threads: the larger thread's own work, not the interval (the slot between and the other "
              "thread's work left out)");
        check(framegen_cpu_need(true, 27'800'000, 0, 5'000'000, 0) == 5'000'000 &&
                  framegen_cpu_need(true, 27'800'000, 0, 0, 0) == 0,
              "need: split threads, the ending thread's begin not seen: the waiting thread's alone");
    }
    {  // Automatic on split threads (ACE): the decision drives the live arm and disarm at the game's next wait, as
       // framegen_wait does (armed at 2x; at the full rate the runtime's own wait unless a slot is still owed, handed
       // over or pending), the slot between made on the ending thread right after the game's xrEndFrame (split_slot,
       // fg.armed as the frame's wait found it). The game's sim work before its begin, its render work from begin to end;
       // the need fed per thread (framegen_cpu_need). 90 Hz.
        struct AutoSplit {
            Run run{true};
            FramegenAutomatic a;
            int64_t sim = 3'000'000, render = 6'000'000;
            int64_t lastEnd = 0;
            int switches = 0, toFull = 0, toTwoX = 0, realWaits = 0, splitWaits = 0;
            uint64_t generatedAtFull = 0;
            // One game frame, the layer's path chosen by the decision as it stands at the game's xrWaitFrame.
            void frame() {
                FramegenPacer& p = run.pacer;
                const bool armed = a.mode() == FramegenAutomatic::Mode::TwoX;
                const bool splitPath = armed || p.owed() || p.handoff();
                XrFrameState s{XR_TYPE_FRAME_STATE};
                FramegenPacer::Waited w;
                XrResult r;
                if (!splitPath && !p.pending()) {
                    r = run.rt.wait(s);  // framegen_wait returns false: the runtime's own wait
                    ++realWaits;
                } else if (splitPath) {
                    r = p.split_wait(armed, run.calls, s, w);
                    ++splitWaits;
                } else {
                    r = p.wait(false, run.calls, s, w);  // disarmed with an early wait pending: its state the game's
                }
                if (XR_FAILED(r))
                    return;
                const int64_t waited = run.rt.now;
                run.rt.now += sim;
                const int64_t simWork = run.rt.now - waited;
                run.rt.begin();
                const int64_t beganAt = run.rt.now;
                if (armed)
                    p.split_began(run.calls);
                run.rt.now += render;
                const XrResult e = run.rt.end(s.predictedDisplayTime, false);
                const int64_t now = run.rt.now;
                // framegen_real_ended: the decision first (this frame's numbers), then the frame's slot as its wait found it.
                if (lastEnd > 0) {
                    const int64_t need = framegen_cpu_need(true, now - lastEnd, 0, simWork, now - beganAt);
                    const FramegenAutomatic::Switch sw = a.frame(now, kPeriod, now - lastEnd, need, 0);
                    if (sw.happened) {
                        ++switches;
                        (sw.to == FramegenAutomatic::Mode::Full ? toFull : toTwoX) += 1;
                    }
                }
                lastEnd = now;
                const uint64_t before = p.stats().generated;
                p.real_ended(e, s.predictedDisplayTime, armed && s.shouldRender);
                if (p.owed() || (armed && (p.kept() || p.pending()))) {
                    FramegenPacer::Waited sw;
                    p.split_slot(armed, run.calls, sw);
                }
                if (!armed)
                    generatedAtFull += p.stats().generated - before;
            }
        };
        {  // A light game (sim 3 ms, render 6 ms of an 11.1 ms refresh): the full rate after the hold, then a heavy
           // stretch (render 15 ms) back to 2x at once, then light again: the full rate after the backoff.
            AutoSplit t;
            for (int i = 0; i < 90 * 8; ++i)
                t.frame();
            const bool fullAfterHold = t.a.mode() == FramegenAutomatic::Mode::Full && t.toFull == 1;
            const uint64_t generatedBefore = t.run.pacer.stats().generated;
            for (int i = 0; i < 90 * 4; ++i)
                t.frame();
            const bool stayedFull = t.a.mode() == FramegenAutomatic::Mode::Full &&
                                    t.run.pacer.stats().generated == generatedBefore;
            t.render = 15'000'000;
            for (int i = 0; i < 20; ++i)
                t.frame();
            const bool backToTwoX = t.a.mode() == FramegenAutomatic::Mode::TwoX && t.toTwoX == 1;
            const uint64_t generatedAtSwitch = t.run.pacer.stats().generated;
            for (int i = 0; i < 90 * 4; ++i)
                t.frame();
            const bool generatingAgain = t.run.pacer.stats().generated > generatedAtSwitch + 100;
            t.render = 6'000'000;
            for (int i = 0; i < 90 * 30; ++i)
                t.frame();
            check(fullAfterHold, "Automatic, split threads: a light game (sim 3, render 6 of 11.1 ms) to the full rate");
            check(stayedFull, "Automatic, split threads: at the full rate nothing generated, the runtime's own waits");
            check(backToTwoX && generatingAgain, "Automatic, split threads: a heavy stretch back to 2x, generating again");
            check(t.a.mode() == FramegenAutomatic::Mode::Full && t.toFull == 2 && t.switches == 3,
                  "Automatic, split threads: light again: the full rate after the backoff");
            check(t.run.rt.violations == 0 && t.generatedAtFull == 0 && t.realWaits > 0 && t.splitWaits > 0,
                  "Automatic, split threads: the runtime's order kept through every switch, no slot made at the full rate");
        }
        {  // A heavy render thread (12 ms of an 11.1 ms refresh) stays at 2x; a heavy sim thread too.
            AutoSplit t;
            t.render = 12'000'000;
            for (int i = 0; i < 90 * 20; ++i)
                t.frame();
            AutoSplit u;
            u.sim = 10'000'000, u.render = 2'000'000;
            for (int i = 0; i < 90 * 20; ++i)
                u.frame();
            check(t.a.mode() == FramegenAutomatic::Mode::TwoX && t.switches == 0 && u.a.mode() == FramegenAutomatic::Mode::TwoX &&
                      u.switches == 0 && t.run.rt.violations == 0 && u.run.rt.violations == 0,
                  "Automatic, split threads: a heavy render or sim thread stays at 2x (its own work over the headroom)");
        }
        {  // The one-thread rule on split threads would read the slot between and the other thread as the game's: a
           // light game's 2x interval (two refreshes) less a short wait reads ~20 ms and never leaves 2x.
            const int64_t oneThread = framegen_cpu_need(false, 2 * kPeriod, 1'000'000, 3'000'000, 6'000'000);
            const int64_t split = framegen_cpu_need(true, 2 * kPeriod, 1'000'000, 3'000'000, 6'000'000);
            check(oneThread > kPeriod && split == 6'000'000,
                  "Automatic, split threads: why the one-thread rule blocked it (the interval read as the need)");
        }
    }
    {  // Automatic on one thread (LMU's path: the need is the interval less the time held in xrWaitFrame,
       // framegen_cpu_need(false, ...)), 90 Hz. At 2x the pacing holds the game to two refreshes, the hold the rest.
       // The defaults (95 / 25 in the code, 90 / 25 in the packages): the return under 11.1 / (kick-in x 1.25).
       // "2x below 55%", headroom 10%: a game needing 13 ms (77 fps of 90) runs at the full rate.
        const auto run = [](double below, double headroom, int64_t work) {
            FramegenAutomatic a;
            a.belowShare = below, a.headroomShare = headroom;
            int64_t now = 0;
            for (int i = 0; i < 90 * 30; ++i) {
                const bool twoX = a.mode() == FramegenAutomatic::Mode::TwoX;
                const int64_t interval = twoX ? 2 * kPeriod : std::max(kPeriod, work);
                const int64_t hold = interval - work;  // the rest of the interval in xrWaitFrame
                now += interval;
                a.frame(now, kPeriod, interval, framegen_cpu_need(false, interval, hold, 0, 0), 0);
            }
            return a.mode() == FramegenAutomatic::Mode::Full;
        };
        check(run(0.90, 0.25, 9'500'000) && !run(0.90, 0.25, 10'200'000) && run(0.95, 0.25, 9'000'000) &&
                  !run(0.95, 0.25, 9'600'000),
              "Automatic, one thread (LMU-like) at the defaults: the full rate under 9.88 ms (90%) / 9.36 ms (95%) of 11.1");
        // The 2.0.1 report: "2x below 92%" / 25%, a game needing 9.5 ms. It holds 90 Hz (86% of a refresh, the kick-in
        // fires only over 12.1 ms) and must leave 2x; before 2.0.1 the return wanted under 8.33 ms and it stayed at 2x
        // for good (fine at 72 Hz, where 75% of a refresh is 10.4 ms).
        check(run(0.92, 0.25, 9'500'000), "Automatic, one thread, 92%/25% at 90 Hz: a 9.5 ms game leaves 2x");
        check(run(0.55, 0.10, 13'000'000) && run(0.55, 0.10, 17'000'000) && !run(0.55, 0.10, 19'000'000),
              "Automatic, one thread, 55%/10%: 13 and 17 ms the full rate (85%, 65%), 19 ms (58%) stays at 2x");
    }
    {  // The live reload's key-by-key comparison (layer/ini_diff.h): a frame gen slider step changes its key alone.
        const IniKeys before = ini_keys_of("; comment\r\n[Experiment]\r\nframegen=1\r\nframegen_auto_below_percent=90\r\n"
                                           "replay_compose = 1 \r\n[quad]\r\nfocus_percent=35\r\n");
        const IniKeys fgStep = ini_keys_of("; comment\r\n[Experiment]\r\nframegen=1\r\nframegen_auto_below_percent=85\r\n"
                                           "replay_compose = 1 \r\n[quad]\r\nfocus_percent=35\r\n");
        const IniKeys focusStep = ini_keys_of("[experiment]\nframegen=1\nframegen_auto_below_percent=90\nreplay_compose=1\n"
                                              "[quad]\nfocus_percent=40\n");
        const std::vector<std::string> a = ini_changed_keys(before, fgStep), b = ini_changed_keys(before, focusStep),
                                       none = ini_changed_keys(before, before);
        check(before.size() == 4 && before.at("experiment/replay_compose") == "1" && a.size() == 1 &&
                  a[0] == "experiment/framegen_auto_below_percent" && ini_framegen_only(a),
              "live keys: a frame gen step is frame generation's keys only");
        check(b.size() == 1 && b[0] == "quad/focus_percent" && !ini_framegen_only(b) && none.empty() && ini_framegen_only(none),
              "live keys: a focus step isn't; nothing changed is nothing to re-apply");
        check(ini_framegen_key("experiment/framegen") && !ini_framegen_key("experiment/framegenx") &&
                  !ini_framegen_key("cheeky/framegen_on") && ini_changed_keys(before, {}).size() == 4,
              "live keys: [experiment] framegen and framegen_* only; a key gone counts");
    }
    {  // Automatic 2x on synthetic timings (72 Hz: a refresh 13.9 ms). The game's frames come every two refreshes at 2x
       // and, at the full rate, every `full` (a refresh when it holds it).
        constexpr int64_t P = 13'888'889;
        const auto drive = [](FramegenAutomatic& a, int64_t& now, int frames, int64_t full, int64_t work, int64_t gpu,
                              int& switches) {
            for (int i = 0; i < frames; ++i) {
                const int64_t interval = a.mode() == FramegenAutomatic::Mode::TwoX ? 2 * P : full;
                now += interval;
                switches += a.frame(now, P, interval, work, gpu).happened ? 1 : 0;
            }
        };
        {  // A light game (work 6 ms, GPU 7 ms): the full rate after the hold, and it stays there holding the refresh.
            FramegenAutomatic a;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 30, P, 6'000'000, 7'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::Full && sw == 1,
                  "Automatic: a light game goes to the full rate and stays there while it holds it");
        }
        {  // A heavy game (work 12 ms of a 13.9 ms refresh, over the return's 11.7 ms at 95% / 25%): stays at 2x.
            FramegenAutomatic a;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 60, P, 12'000'000, 9'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::TwoX && sw == 0, "Automatic: a heavy game stays at 2x");
        }
        {  // At the full rate: a single missed refresh doesn't switch; three in a row: 2x at once.
            FramegenAutomatic a;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 10, P, 6'000'000, 6'000'000, sw);
            const bool full = a.mode() == FramegenAutomatic::Mode::Full;
            drive(a, now, 1, 2 * P, 6'000'000, 6'000'000, sw);  // a spike
            drive(a, now, 20, P, 6'000'000, 6'000'000, sw);
            check(full && a.mode() == FramegenAutomatic::Mode::Full && sw == 1,
                  "Automatic: a single missed refresh doesn't switch");
            drive(a, now, 3, 2 * P, 6'000'000, 6'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::TwoX && sw == 2, "Automatic: missed refreshes in a row: 2x at once");
        }
        {  // Borderline: light enough at 2x, but missing refreshes at the full rate. The backoff spaces the tries out.
            FramegenAutomatic a;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 120, 2 * P, 8'000'000, 8'000'000, sw);  // ~4 minutes (frames at 2x come two refreshes apart)
            std::printf("     Automatic borderline: %d switches in %.0f s\n", sw, static_cast<double>(now) / 1e9);
            check(sw >= 2 && sw <= 14, "Automatic: a borderline scene backs off (a try a minute at most, not flapping)");
        }
        {  // A loading screen (frames 7 refreshes apart): not counted, the state stays as it was.
            FramegenAutomatic a;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 10, P, 6'000'000, 6'000'000, sw);
            const auto was = a.mode();
            for (int i = 0; i < 200; ++i) {
                now += 7 * P;
                sw += a.frame(now, P, 7 * P, 90'000'000, 9'000'000).happened ? 1 : 0;
            }
            check(was == FramegenAutomatic::Mode::Full && a.mode() == was && sw == 1,
                  "Automatic: a loading screen switches nothing");
        }
        {  // The player's kick-in: "use 2x below 60 fps" at 72 Hz (83%): three missed refreshes in ten ride through; a
           // sustained rate under 60 goes to 2x. At the default (95%) the same three switch.
            FramegenAutomatic a;
            a.belowShare = 0.83;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 10, P, 6'000'000, 6'000'000, sw);
            drive(a, now, 3, 2 * P, 6'000'000, 6'000'000, sw);
            drive(a, now, 7, P, 6'000'000, 6'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::Full && sw == 1, "Automatic at 60 fps of 72: a dip rides through");
            for (int i = 0; i < 72 && a.mode() == FramegenAutomatic::Mode::Full; ++i) {  // 54 fps: one refresh in four missed
                const int64_t interval = i % 4 == 0 ? 2 * P : P;
                now += interval;
                sw += a.frame(now, P, interval, 6'000'000, 6'000'000).happened ? 1 : 0;
            }
            check(a.mode() == FramegenAutomatic::Mode::TwoX && sw == 2, "Automatic at 60 fps of 72: under 60 for a second: 2x");
        }
        {  // The headroom's edges: at 10% the full rate with a need of 12 ms of 13.9; at 50% (return under 9.75 ms) not
           // with 10 ms, yes with 6.
            FramegenAutomatic a;
            a.headroomShare = 0.10;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 10, P, 12'000'000, 9'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::Full, "Automatic, 10% headroom: a need of 12 ms of 13.9 is the full rate");
            FramegenAutomatic b;
            b.headroomShare = 0.50;
            now = 0, sw = 0;
            drive(b, now, 72 * 10, P, 10'000'000, 10'000'000, sw);
            check(b.mode() == FramegenAutomatic::Mode::TwoX, "Automatic, 50% headroom: 10 ms of 13.9 stays at 2x");
            drive(b, now, 72 * 10, P, 6'000'000, 6'000'000, sw);
            check(b.mode() == FramegenAutomatic::Mode::Full, "Automatic, 50% headroom: 6 ms is the full rate");
        }
        {  // trim2's return rule. "Use 2x below 55%", headroom 10% (the trim1 run): the game at 57-67 fps of 72 (a need of
           // 15-17.5 ms of 13.9) runs at the full rate: its predicted share (80-93%) over 55% x 1.1 = 60.5%. Before trim2
           // it stayed at 2x (the need over 90% of a refresh).
            for (const int64_t need : {15'000'000ll, 16'000'000ll, 17'500'000ll}) {
                FramegenAutomatic a;
                a.belowShare = 0.55, a.headroomShare = 0.10;
                int64_t now = 0;
                int sw = 0;
                drive(a, now, 72 * 60, need, need, 9'000'000, sw);  // at the full rate a frame every `need`
                check(a.mode() == FramegenAutomatic::Mode::Full && sw == 1,
                      ("Automatic 55%/10%: a need of " + std::to_string(need / 1'000'000.0).substr(0, 4) +
                       " ms of 13.9 is the full rate and stays there").c_str());
            }
            FramegenAutomatic heavy;  // 25 ms: predicted 56%, under 60.5%: 2x
            heavy.belowShare = 0.55, heavy.headroomShare = 0.10;
            int64_t now = 0;
            int sw = 0;
            drive(heavy, now, 72 * 30, 25'000'000, 25'000'000, 9'000'000, sw);
            check(heavy.mode() == FramegenAutomatic::Mode::TwoX && sw == 0 &&
                      std::abs(heavy.last_predicted_share() - P / 25e6) < 1e-6,
                  "Automatic 55%/10%: a need of 25 ms (predicted 56%) stays at 2x");
        }
        {  // Below the refresh-held edge: 75%/25% returns at a predicted 93.75% (a need under 14.8 ms of 13.9).
            FramegenAutomatic a, b;
            a.belowShare = b.belowShare = 0.75;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 30, 14'500'000, 14'500'000, 9'000'000, sw);
            now = 0;
            int swb = 0;
            drive(b, now, 72 * 30, 15'500'000, 15'500'000, 9'000'000, swb);
            check(a.mode() == FramegenAutomatic::Mode::Full && b.mode() == FramegenAutomatic::Mode::TwoX &&
                      std::abs(a.return_share() - 0.9375) < 1e-9,
                  "Automatic 75%/25%: 14.5 ms (predicted 96%) the full rate, 15.5 ms (90%) stays at 2x");
        }
        {  // A threshold over 100% (the defaults, 90-95 / 25) is one rule with the rest since 2.0.1: the need under a
           // refresh / (kick-in x (1 + headroom)), 12.1 ms of 13.9 at 92% / 25%. Before, it was capped at the need under
           // 75% of a refresh (10.4 ms), far under the kick-in's 15.1 ms: a game between held the refresh at the full
           // rate but never left 2x.
            bool ok = true;
            for (const double below : {0.90, 0.92, 0.95, 0.85}) {
                for (const int64_t need : {9'000'000ll, 10'300'000ll, 10'500'000ll, 11'500'000ll, 12'000'000ll, 13'000'000ll}) {
                    FramegenAutomatic a;
                    a.belowShare = below;
                    int64_t now = 0;
                    int sw = 0;
                    drive(a, now, 72 * 20, P, need, need, sw);
                    const bool expect = static_cast<double>(need) < static_cast<double>(P) / (below * 1.25);
                    ok = ok && (a.mode() == FramegenAutomatic::Mode::Full) == expect;
                }
            }
            check(ok, "Automatic at 85-95% / 25%: the full rate again with the need under a refresh / (kick-in x 1.25)");
        }
        {  // A settings change starts the backoff over: a borderline scene backed off to a minute, then the player lowers
           // the kick-in and it's tried after the 5 s hold, not the minute.
            FramegenAutomatic a;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 120, 2 * P, 8'000'000, 8'000'000, sw);  // borderline (as above): backing off
            while (a.mode() != FramegenAutomatic::Mode::TwoX)
                drive(a, now, 1, 2 * P, 8'000'000, 8'000'000, sw);
            a.belowShare = 0.55, a.headroomShare = 0.10;
            a.settings_changed();
            const int64_t changedAt = now;
            while (a.mode() == FramegenAutomatic::Mode::TwoX && now - changedAt < 30'000'000'000)
                drive(a, now, 1, P, 8'000'000, 8'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::Full && now - changedAt < 7'000'000'000,
                  "Automatic: a settings change is tried after the hold, the backoff started over");
        }
        {  // The test cycle: the states in turn every 10 s, whatever the numbers.
            FramegenAutomatic a;
            a.cycleNs = 10'000'000'000;
            int64_t now = 0;
            int sw = 0;
            for (int i = 0; i < 72 * 35; ++i) {
                now += P;
                sw += a.frame(now, P, P, 12'000'000, 12'000'000).happened ? 1 : 0;
            }
            check(sw == 3, "Automatic: the test cycle switches every 10 s");
        }
    }
    {  // The glitch capture's slots: 4 s for 2990x2401 eyes; fewer for 5192x4168 (the 200 MB budget); never under 8.
        check(warp_snap_slots(2990, 2401) == 144, "the glitch capture: 144 slots at 2990x2401 eyes");
        const unsigned big = warp_snap_slots(5192, 4168);
        const uint64_t bytes = uint64_t(big) * 2 * 2 * ((5192 + 15) / 16) * ((4168 + 15) / 16) * 4;
        check(big >= 8 && big <= 144 && bytes <= (200ull << 20), "the glitch capture: within 200 MB at 5192x4168 eyes");
        check(warp_snap_slots(100000, 100000) == 8, "the glitch capture: at least 8 slots");
    }
    {  // The push's fraction from the game's own frame starts: half at its steady rate, held to 0.35-0.65 (a refresh past N
       // after two real frames a refresh apart by display is still the game's step of two refreshes: a half).
        check(close_to(warp_fraction_game(13'888'889, 27'777'778), 0.5, 1e-4), "the game's step: half at half rate");
        check(close_to(warp_fraction_game(13'888'889, 13'888'889), 0.65, 1e-6) &&
                  close_to(warp_fraction_game(13'888'889, 100'000'000), 0.35, 1e-6),
              "held to 0.35-0.65 (a short step can't double the push)");
        check(close_to(warp_fraction_game(0, 27'777'778), 0.5, 1e-6) && close_to(warp_fraction_game(13'888'889, 0), 0.5, 1e-6),
              "without both: a half");
    }
    {  // The push's fraction of the vectors: the slot's time past N over the vectors' span (N-1 -> N).
        check(close_to(warp_fraction(400, 300, 100), 0.5, 1e-6), "half rate: half the vectors");
        check(close_to(warp_fraction(500, 400, 100), 1.0 / 3, 1e-6), "after a frame of three periods: a third");
        check(close_to(warp_fraction(300, 200, 150), 1.0, 1e-6) && close_to(warp_fraction(3000, 200, 100), 1.0, 1e-6),
              "at most the whole span");
        check(close_to(warp_fraction(300, 200, -1), 0.5, 1e-6) && close_to(warp_fraction(300, 200, 200), 0.5, 1e-6),
              "without both frames: a half");
    }
    {  // The head's turn between two real frames (the colour check): none for the same orientation; a quarter turn left
       // (about +y) between them takes frame N's forward (-z) to the frame before's left (-x).
        const float same[4] = {0.1f, 0.2f, 0.3f, 0.9273618f};
        float m[9];
        warp_turn(same, same, m);
        check(close_to(m[0], 1, 1e-5) && close_to(m[4], 1, 1e-5) && close_to(m[8], 1, 1e-5) && close_to(m[1], 0, 1e-5) &&
                  close_to(m[5], 0, 1e-5),
              "the same orientation: no turn");
        const float ident[4] = {0, 0, 0, 1}, left[4] = {0, 0.70710678f, 0, 0.70710678f};
        warp_turn(ident, left, m);
        const float x = -m[2], y = -m[5], z = -m[8];  // frame N's (0, 0, -1) in the frame before's eye
        check(close_to(x, -1, 1e-5) && close_to(y, 0, 1e-5) && close_to(z, 0, 1e-5),
              "a quarter turn left: frame N's forward was the frame before's left");
    }
    {  // The head-only reprojection (WarpHead, warp_head_vector): a still world point's vector as a game whose vectors
       // carry the head's motion would give it, from two camera poses; what's left after taking the head out.
        const auto quat = [](float ax, float ay, float az, float angle, float (&q)[4]) {
            const float n = std::sqrt(ax * ax + ay * ay + az * az), s = std::sin(angle / 2) / n;
            q[0] = ax * s, q[1] = ay * s, q[2] = az * s, q[3] = std::cos(angle / 2);
        };
        const float tan[4] = {-1.2f, 0.9f, 1.0f, -1.0f}, prevTan[4] = {-1.1f, 1.0f, 0.95f, -1.05f};
        const float w = 1000, h = 900;
        // The camera's view of a world point P: its render pixel and distance (false: behind it).
        const auto project = [&](const float (&m)[9], const float (&p)[3], const float (&t)[4], const float (&world)[3],
                                 float& px, float& py, float& dist) {
            const float d[3] = {world[0] - p[0], world[1] - p[1], world[2] - p[2]};
            float v[3];
            for (int r = 0; r < 3; ++r)
                v[r] = m[0 * 3 + r] * d[0] + m[1 * 3 + r] * d[1] + m[2 * 3 + r] * d[2];
            if (v[2] >= 0)
                return false;
            dist = -v[2];
            px = (v[0] / dist - t[0]) / (t[1] - t[0]) * w;
            py = (t[2] - v[1] / dist) / (t[2] - t[3]) * h;
            return true;
        };
        // The world point drawn at render pixel (x, y), `dist` along the camera's forward axis.
        const auto unproject = [&](const float (&m)[9], const float (&p)[3], float x, float y, float dist, float (&world)[3]) {
            const float d[3] = {(tan[0] + x / w * (tan[1] - tan[0])) * dist, (tan[2] - y / h * (tan[2] - tan[3])) * dist, -dist};
            for (int r = 0; r < 3; ++r)
                world[r] = p[r] + m[r * 3 + 0] * d[0] + m[r * 3 + 1] * d[1] + m[r * 3 + 2] * d[2];
        };
        // The residual at pixel (x, y) of a still point `dist` away, the cameras `now` and `before` (each a frame and a
        // position), the depth given to the reprojection `given` (1e30: none).
        const auto residual = [&](const float (&mc)[9], const float (&pc)[3], const float (&mp)[9], const float (&pp)[3],
                                  float x, float y, float dist, float given) {
            float world[3], bx = 0, by = 0, bd = 0;
            unproject(mc, pc, x, y, dist, world);
            if (!project(mp, pp, prevTan, world, bx, by, bd))
                return 1e9f;
            const Vec2 seen{bx - x, by - y};  // the game's vector: towards the frame before, render pixels
            const Vec2 head = warp_head_vector(warp_head(mc, pc, mp, pp, prevTan), tan, w, h, x, y, given);
            return std::hypot(seen.x - head.x, seen.y - head.y);
        };
        float qc[4], qp[4], mc[9], mp[9];
        quat(0.2f, 1.0f, 0.1f, 0.35f, qc);
        quat(0.25f, 1.0f, -0.05f, 0.31f, qp);  // ~2.5 degrees of turn (yaw and a little pitch, roll) between the frames
        warp_view_frame(qc, nullptr, mc);
        warp_view_frame(qp, nullptr, mp);
        const float pc[3] = {0.1f, 1.2f, -0.3f}, still[3] = {0.1f, 1.2f, -0.3f}, moved[3] = {0.13f, 1.19f, -0.32f};
        float worst = 0, worstNoDepth = 0;
        for (const float x : {50.0f, 500.0f, 950.0f})
            for (const float y : {40.0f, 450.0f, 870.0f}) {
                worst = std::max(worst, residual(mc, pc, mp, still, x, y, 7.0f, 7.0f));
                worstNoDepth = std::max(worstNoDepth, residual(mc, pc, mp, still, x, y, 7.0f, 1e30f));
            }
        check(worst < 0.01f && worstNoDepth < 0.01f,
              "a pure head turn: no residual motion, with or without the depth (the turn needs none)");
        // The turn the game's vector held: tens of pixels, all of it the head's.
        {
            float world[3], bx, by, bd;
            unproject(mc, pc, 500, 450, 7.0f, world);
            check(project(mp, still, prevTan, world, bx, by, bd) && std::hypot(bx - 500, by - 450) > 20,
                  "the turn moved the point tens of pixels in the game's vectors");
        }
        float moveWorst = 0, moveNoDepth = 0;
        for (const float x : {50.0f, 500.0f, 950.0f})
            for (const float y : {40.0f, 450.0f, 870.0f}) {
                moveWorst = std::max(moveWorst, residual(mc, pc, mp, moved, x, y, 1.5f, 1.5f));
                moveNoDepth = std::max(moveNoDepth, residual(mc, pc, mp, moved, x, y, 1.5f, 1e30f));
            }
        check(moveWorst < 0.01f, "a head turn and move: no residual with the point's depth");
        check(moveNoDepth > 1.0f, "a head move needs the depth (without it, near points keep a residual)");
        // A focus view turned against its eye (its frame E R^T): the same, in its own tangents.
        const float rot[9] = {0.9950042f, 0, 0.0998334f, 0, 1, 0, -0.0998334f, 0, 0.9950042f};
        float fc[9], fp[9];
        warp_view_frame(qc, rot, fc);
        warp_view_frame(qp, rot, fp);
        check(residual(fc, pc, fp, moved, 300, 600, 3.0f, 3.0f) < 0.01f,
              "a turned focus view: no residual for a still point either");
        // A moving car: what's left is its own motion, the head's taken out.
        {
            float world[3], bx, by, bd;
            unproject(mc, pc, 500, 450, 10.0f, world);
            const float before[3] = {world[0] - 0.4f, world[1], world[2]};  // 0.4 m to the right since the frame before
            check(project(mp, still, prevTan, before, bx, by, bd), "the car in view the frame before");
            const Vec2 head = warp_head_vector(warp_head(mc, pc, mp, still, prevTan), tan, w, h, 500, 450, 10.0f);
            float carX, carY, carD;
            float mp0[9];
            warp_view_frame(qc, nullptr, mp0);
            check(project(mp0, pc, tan, before, carX, carY, carD), "the car seen from this frame's camera");
            const Vec2 left{(bx - 500) - head.x, (by - 450) - head.y};
            const Vec2 own{(carX - 500), (carY - 450)};  // its own motion, from where the camera stands now
            check(std::hypot(left.x - own.x, left.y - own.y) < 0.15f * std::hypot(own.x, own.y) && std::hypot(left.x, left.y) > 5,
                  "a moving car: its own motion left, the head's taken out");
        }
        WarpHead off;
        const Vec2 none = warp_head_vector(off, tan, w, h, 500, 450, 7.0f);
        check(none.x == 0 && none.y == 0, "headRemoved (WarpHead off): nothing taken out");
    }
    {  // The soft suppression: no share below half the thresholds, all of it above one and a half, rising between.
        const WarpThresholds t = warp_thresholds(90);
        check(warp_blend(t.residualPx * 0.4f, 0, 1, t) == 0 && warp_blend(t.residualPx * 1.6f, 0, 1, t) == 1,
              "unsettled: none below half the threshold, all above one and a half");
        const float mid = warp_blend(t.residualPx, 0, 1, t);
        check(mid > 0.3f && mid < 0.7f, "and soft between (no hard cut)");
        check(warp_blend(0, t.motionPx * 2, t.depthRatio * 2, t) == 1 && warp_blend(0, t.motionPx * 2, 1.0f, t) == 0,
              "disoccluded only where the motions are apart and p lies farther");
        check(warp_blend(100, 100, 100, warp_thresholds(0)) == 0, "suppression off: none");
    }
    {  // The reactive mask (ACE's DLSS bias mask): frame N's own pixel by the mask's value over the threshold.
        check(warp_reactive_weight(0.0f, 0.1f) == 0 && warp_reactive_weight(0.1f, 0.1f) == 0,
              "reactive: none at or under the threshold (0.1)");
        check(warp_reactive_weight(0.25f, 0.1f) == 0.25f && warp_reactive_weight(1.0f, 0.1f) == 1.0f,
              "reactive: over it, frame N's pixel by the mask's own value (a full mask: all of it)");
        check(warp_reactive_weight(1.5f, 0.1f) == 1.0f && warp_reactive_weight(-0.5f, 0.1f) == 0,
              "reactive: held to 0-1");
        check(warp_reactive_weight(0.05f, 0.0f) == 0.05f && warp_reactive_weight(0.9f, 1.0f) == 0,
              "reactive: threshold 0 takes every marked texel; 1 none");
        check(warp_reactive_hold(0.0f, 0.0f, 0.1f) == 0, "reactive: no mask at q nor where the gather came from: unchanged");
        check(warp_reactive_hold(0.0f, 0.8f, 0.1f) == 0.8f && warp_reactive_hold(0.6f, 0.05f, 0.1f) == 0.6f,
              "reactive: a particle at q kept; one at p not pulled over q (the larger hold)");
        check(warp_reactive_threshold_of(L"0.1") == 0.1f && warp_reactive_threshold_of(L"0.35") == 0.35f,
              "reactive threshold: read as written");
        check(warp_reactive_threshold_of(L"") == kWarpReactiveThreshold &&
                  warp_reactive_threshold_of(nullptr) == kWarpReactiveThreshold &&
                  warp_reactive_threshold_of(L"abc") == kWarpReactiveThreshold && kWarpReactiveThreshold == 0.1f,
              "reactive threshold: missing or not a number: 0.1");
        check(warp_reactive_threshold_of(L"2") == 1.0f && warp_reactive_threshold_of(L"-1") == 0.0f,
              "reactive threshold: held to 0-1");
        check(FramegenWarpSettings{}.reactiveThreshold == kWarpReactiveThreshold, "reactive threshold: 0.1 by default");
        // The glass mask: the scene after its translucent layers against the opaque scene behind them.
        {
            const float road[3] = {0.20f, 0.20f, 0.20f};
            check(warp_glass_value(road, road) == 0, "glass: no translucent layer, no glass");
            const float tinted[3] = {0.18f, 0.18f, 0.18f};  // a clear windshield: 10% darker
            check(std::fabs(warp_glass_value(tinted, road) - 0.02f / 0.201f) < 1e-4f, "glass: a clear windshield ~0.1");
            const float reflected[3] = {0.6f, 0.55f, 0.5f};  // the dash reflected in it in daylight
            check(warp_glass_value(reflected, road) > 0.6f, "glass: a reflection over the road: well over the threshold");
            const float bright[3] = {20.0f, 20.0f, 20.0f}, brighter[3] = {22.0f, 22.0f, 22.0f};
            const float dark[3] = {0.02f, 0.02f, 0.02f}, darker[3] = {0.022f, 0.022f, 0.022f};
            check(std::fabs(warp_glass_value(brighter, bright) - warp_glass_value(darker, dark)) < 0.01f,
                  "glass: scale-free (the same change in the sun and in a tunnel)");
            const float hot[3] = {50.0f, 0, 0};
            check(warp_glass_value(hot, dark) <= 1.0f && warp_glass_value(dark, hot) <= 1.0f, "glass: held to 0-1");
        }
        check(FramegenWarpSettings{}.glassMode == 0 && FramegenWarpSettings{}.glassThreshold == kWarpGlassThreshold,
              "glass: warped as everything else (mode 0) by default, threshold 0.15");
        check(warp_glass_mode_of(L"0") == 0 && warp_glass_mode_of(L"1") == 1 && warp_glass_mode_of(L"2") == 2 &&
                  warp_glass_mode_of(L"7") == 2 && warp_glass_mode_of(L"-3") == 0,
              "glass mode: 0-2, held to them");
        check(warp_glass_mode_of(L"warp") == 0 && warp_glass_mode_of(L" hold") == 1 && warp_glass_mode_of(L"layers") == 2 &&
                  warp_glass_mode_of(L"") == 0 && warp_glass_mode_of(nullptr) == 0 && warp_glass_mode_of(L"x") == 0,
              "glass mode: by name; missing or not a number: 0");
        check(warp_glass_mode_run(0) == 0 && warp_glass_mode_run(1) == 1 && warp_glass_mode_run(2) == 1,
              "glass mode: two layers not made: run as hold");
        // framegen_head_removal and the head removal check.
        check(FramegenWarpSettings{}.headRemoval == 1 && warp_head_removal_of(L"") == 1 && warp_head_removal_of(nullptr) == 1 &&
                  warp_head_removal_of(L"0") == 0 && warp_head_removal_of(L"off") == 0 && warp_head_removal_of(L" 6") == 6 &&
                  warp_head_removal_of(L"9") == 6 && warp_head_removal_of(L"-1") == 0 && warp_head_removal_of(L"x") == 1,
              "head removal: 1 by default, 0-6 held to them");
        check(FramegenWarpSettings{}.softBlend, "soft blend: on by default");
        {  // framegen_sweep
            bool steps = true;
            for (int k = 1; k <= kWarpSweepSteps; ++k) {
                const WarpSweepStep st = warp_sweep_step(k);
                const bool off = k == 1 || k == 4, held = k == 3 || k == 6;
                steps = steps && st.frameGen == !off && (off || st.glassMode == (held ? 1 : 0));
            }
            check(kWarpSweepSteps == 6 && steps && kWarpSweepHeadRemoval == 1 && kWarpSweepSoftBlend,
                  "sweep: 1 and 4 frame generation off, 2 and 5 on with the glass warped, 3 and 6 on with it held");
            constexpr int64_t kS = 1'000'000'000;
            check(warp_sweep_index(0, 60 * kS) == 1 && warp_sweep_index(59 * kS, 60 * kS) == 1 &&
                      warp_sweep_index(60 * kS, 60 * kS) == 2 && warp_sweep_index(359 * kS, 60 * kS) == 6 &&
                      warp_sweep_index(360 * kS, 60 * kS) == 7 && warp_sweep_index(9999 * kS, 60 * kS) == 7,
                  "sweep: a step each period, then done");
            check(warp_sweep_capture_ns(60 * kS) == 30 * kS && warp_sweep_capture_ns(20 * kS) == 10 * kS,
                  "sweep: the capture 30 s in, or half a shorter step");
        }
        {  // framegen_sweep=1: the trims' A/B (ace-framegen-trim1)
            bool steps = true;
            for (int k = 1; k <= kWarpSweepSteps; ++k) {
                const WarpSweepStep st = warp_sweep_step(k, kWarpSweepTrims);
                const bool off = k == 3 || k == 6, untrimmed = k == 2 || k == 5;
                steps = steps && st.frameGen == !off && st.glassMode == -1 && st.trims == (off ? -1 : untrimmed ? 0 : 1);
            }
            check(steps, "trim sweep: 1 and 4 trims on, 2 and 5 trims off, 3 and 6 frame generation off, glass left");
            check(warp_sweep_kind_of(0) == 0 && warp_sweep_kind_of(1) == kWarpSweepTrims &&
                      warp_sweep_kind_of(2) == kWarpSweepGlass && warp_sweep_kind_of(3) == kWarpSweepAutomatic &&
                      warp_sweep_kind_of(4) == 0 && warp_sweep_kind_of(-1) == 0,
                  "framegen_sweep: 1 the trims, 2 the glass, 3 Automatic's settings, others off");
            {  // framegen_sweep=3 (ace-framegen-trim2): four steps, defaults and below 55 headroom 10 in turn
                constexpr int64_t kS = 1'000'000'000;
                const WarpSweepAuto a1 = warp_sweep_auto_step(1), a2 = warp_sweep_auto_step(2),
                                    a3 = warp_sweep_auto_step(3), a4 = warp_sweep_auto_step(4);
                check(warp_sweep_steps(kWarpSweepAutomatic) == 4 && warp_sweep_steps(kWarpSweepTrims) == 6 &&
                          a1.belowPercent == 90 && a1.headroomPercent == 25 && a2.belowPercent == 55 &&
                          a2.headroomPercent == 10 && a3.belowPercent == 90 && a3.headroomPercent == 25 &&
                          a4.belowPercent == 55 && a4.headroomPercent == 10,
                      "Automatic sweep: 90/25, 55/10, 90/25, 55/10");
                check(warp_sweep_index(239 * kS, 60 * kS, 4) == 4 && warp_sweep_index(240 * kS, 60 * kS, 4) == 5 &&
                          warp_sweep_index(9999 * kS, 60 * kS, 4) == 5,
                      "Automatic sweep: done after its four steps");
            }
            check(warp_sweep_step(1).glassMode == 0 && warp_sweep_step(1).trims == -1, "the glass sweep by default, trims left");
            const FramegenWarpSettings d;
            check(d.trimCounts && d.trimFlush && d.trimGuard, "trims: on by default");
            check(warp_count_every(kWarpCountMaskDefault) == 16 && warp_count_every(kWarpCountMaskTrimmed) == 256,
                  "counted pixels: every 16th (4x4), trimmed every 256th (16x16)");
        }
        {
            float sx, sy;
            warp_head_removal_scale(0, sx, sy);
            bool ok = sx == 0 && sy == 0;
            warp_head_removal_scale(2, sx, sy);
            ok = ok && sx == 1 && sy == -1;
            warp_head_removal_scale(3, sx, sy);
            ok = ok && sx == -1 && sy == 1;
            warp_head_removal_scale(4, sx, sy);
            ok = ok && sx == 0.5f && sy == 0.5f;
            warp_head_removal_scale(5, sx, sy);
            ok = ok && sx == 2 && sy == 2;
            warp_head_removal_scale(6, sx, sy);
            check(ok && sx == 1 && sy == 1, "head removal: each mode's factor on head_vector");
        }
        {  // car-attached texels whose game vectors are head_vector with y flipped: the check names "y flipped"
            std::vector<WarpHeadSample> flipped, made, none;
            for (int i = 0; i < 50; ++i) {
                const float hx = 0.3f + 0.01f * i, hy = 2.0f - 0.02f * i;
                flipped.push_back({hx, -hy, hx, hy, -hx, -hy});
                made.push_back({hx, hy, hx, hy, -hx, -hy});
                none.push_back({0, 0, hx, hy, -hx, -hy});
            }
            const WarpHeadClass f = warp_head_class(flipped), m = warp_head_class(made), n = warp_head_class(none);
            check(f.best == 2 && f.med[2] < 1e-6f && f.med[1] > 1.0f, "head check: the y-flipped convention found");
            check(m.best == 1 && m.med[1] < 1e-6f && std::fabs(m.rx) < 1e-6f && std::fabs(m.ry) < 1e-6f,
                  "head check: as made leaves no residual when the game's vectors are head_vector");
            check(n.best == 0 && n.med[0] == 0, "head check: game vectors of 0 (no head motion in them): off is best");
            check(warp_head_class({}).best == -1 && warp_head_class({}).n == 0, "head check: no samples");
        }
        {  // the read-back's decoding
            check(warp_half(0x3c00) == 1.0f && warp_half(0xc000) == -2.0f && warp_half(0) == 0.0f &&
                      warp_half(0x3800) == 0.5f && warp_half(0x0001) > 0.0f && warp_half(0x0001) < 1e-6f,
                  "head check: half floats decoded");
            const uint16_t texel[2] = {0x3c00, 0xc000};
            float x = 0, y = 0;
            check(warp_vector_texel(DXGI_FORMAT_R16G16_FLOAT, reinterpret_cast<const uint8_t*>(texel), x, y) && x == 1.0f &&
                      y == -2.0f && warp_vector_texel_bytes(DXGI_FORMAT_R16G16_FLOAT) == 4 &&
                      !warp_vector_texel(DXGI_FORMAT_R8G8_UNORM, reinterpret_cast<const uint8_t*>(texel), x, y),
                  "head check: R16G16_FLOAT vectors read");
            const float d32 = 0.25f;
            float d = 0;
            unsigned bytes = 0;
            check(warp_depth_texel(DXGI_FORMAT_R32_FLOAT, reinterpret_cast<const uint8_t*>(&d32), d, bytes) && d == 0.25f &&
                      bytes == 4,
                  "head check: R32_FLOAT depth read");
            // ACE's reversed depth: depth = t0 + t1 / distance
            check(std::fabs(warp_distance_of(0.1f / 2.0f, 0, 0.1f, true) - 2.0f) < 1e-4f &&
                      warp_distance_of(0, 0, 0.1f, true) >= 1e29f,
                  "head check: distance from reversed depth (the sky: none)");
        }
        check(warp_glass_threshold_of(L"0.3") == 0.3f && warp_glass_threshold_of(L"") == kWarpGlassThreshold &&
                  warp_glass_threshold_of(L"0") == 0.01f && warp_glass_threshold_of(L"5") == 1.0f,
              "glass threshold: 0.01-1, missing: 0.15");
        check(warp_glass_hold(0.5f, 0.5f, 0.5f, 0.5f, 0.3f, 0.6f, 0.15f) == 1 && warp_glass_hold(0.1f, 0.1f, 0.1f, 0.1f, 0.5f, 0.5f, 0.15f) == 0,
              "glass hold: binary inside and outside (no partial values)");
        check(std::fabs(warp_glass_hold(0.9f, 0.0f, 0.9f, 0.0f, 0.25f, 0.5f, 0.15f) - 0.75f) < 1e-6f,
              "glass hold: a one-texel bilinear edge");
        {
            float part[4];
            warp_crop_part(0.5f, 0.5f, 5190, 4168, part);
            check(std::fabs(part[2] * 5190 - 1024) < 0.5f && std::fabs(part[3] * 4168 - 640) < 0.5f &&
                      std::fabs(part[0] + part[2] / 2 - 0.5f) < 1e-6f,
                  "crop: 1024x640 of the eye around its point");
            warp_crop_part(0.99f, 0.01f, 5190, 4168, part);
            check(std::fabs(part[0] + part[2] - 1) < 1e-6f && part[1] == 0, "crop: kept inside the eye at its edges");
            warp_crop_part(0.5f, 0.5f, 800, 600, part);
            check(part[0] == 0 && part[1] == 0 && part[2] == 1 && part[3] == 1, "crop: a smaller eye whole");
        }
        check(kWarpGlassOffset == kWarpCounters + 512 && kWarpCountsTotal == kWarpGlassOffset + 8,
              "glass: its 8 counters after the histogram");
        // framegen_reactive_bits: the mask read as the game's bit flags (ACE's post_process_flags).
        check(FramegenWarpSettings{}.reactiveBits == kWarpReactiveBitsUnset && kWarpReactiveBitsDefault == 0 &&
                  !FramegenWarpSettings{}.debugReactive && !FramegenWarpSettings{}.diag,
              "reactive bits: the ini's unset by default (the mod's default, else off), no tint, no diagnostic lines");
        check(warp_reactive_bits_effective(kWarpReactiveBitsUnset, 0) == 0 &&
                  warp_reactive_bits_effective(kWarpReactiveBitsUnset, 0xff) == 0xff &&
                  warp_reactive_bits_effective(kWarpReactiveBitsUnset, kWarpReactiveThresholdMode) ==
                      kWarpReactiveThresholdMode,
              "reactive bits, no ini key: the mod's default (ACE 0xff), else the core's: off");
        check(warp_reactive_bits_effective(0, 0xff) == 0 && warp_reactive_bits_effective(0x20, 0xff) == 0x20 &&
                  warp_reactive_bits_effective(kWarpReactiveThresholdMode, 0xff) == kWarpReactiveThresholdMode &&
                  warp_reactive_bits_effective(0x04, 0) == 0x04,
              "reactive bits: the ini's key overrides the mod's default (0 turns ACE's off)");
        check(warp_reactive_bits_effective(kWarpReactiveBitsUnset, 300) == 0 &&
                  warp_reactive_bits_effective(kWarpReactiveBitsUnset, -7) == 0,
              "reactive bits: a mod's value out of range: the core's default");
        check(warp_reactive_bits_of(L"0x20") == 0x20 && warp_reactive_bits_of(L"32") == 32 &&
                  warp_reactive_bits_of(L" 0x0C") == 12 && warp_reactive_bits_of(L"511") == 255,
              "reactive bits: decimal or hex, held to a byte");
        check(warp_reactive_bits_of(L"") == kWarpReactiveBitsUnset && warp_reactive_bits_of(nullptr) == kWarpReactiveBitsUnset &&
                  warp_reactive_bits_of(L"abc") == kWarpReactiveBitsUnset && warp_reactive_bits_of(L"0") == 0,
              "reactive bits: missing or not a number: unset (the mod's default); 0 off");
        check(warp_reactive_bits_of(L"threshold") == kWarpReactiveThresholdMode &&
                  warp_reactive_bits_of(L"-1") == kWarpReactiveThresholdMode,
              "reactive bits: 'threshold' or negative: the old threshold on the value");
        check(warp_reactive_bit_hold(0x20, 0x20) == 1 && warp_reactive_bit_hold(0x24, 0x04) == 1 &&
                  warp_reactive_bit_hold(0x20, 0x04) == 0 && warp_reactive_bit_hold(0, 0xff) == 0 &&
                  warp_reactive_bit_hold(0xff, 0) == 0,
              "reactive bits: a texel held fully where it has one of the bits, else not at all");
        check(warp_reactive_bits_hold(1, 1, 1, 1, 0.3f, 0.7f) == 1 && warp_reactive_bits_hold(0, 0, 0, 0, 0.5f, 0.5f) == 0,
              "reactive bits: inside a held region all of it, outside none (no partial values)");
        check(std::fabs(warp_reactive_bits_hold(1, 0, 1, 0, 0.25f, 0.5f) - 0.75f) < 1e-6f &&
                  std::fabs(warp_reactive_bits_hold(1, 0, 0, 0, 0.5f, 0.5f) - 0.25f) < 1e-6f,
              "reactive bits: a one-texel bilinear feather at its edge (each corner's flag test, then weighted)");
        {
            uint64_t hist[256] = {};
            hist[0] = 900, hist[0x20] = 80, hist[0x05] = 20;
            const std::string top = warp_mask_top_bytes(hist, 1000, 8);
            check(top == "0 (0x00) 90.00%, 32 (0x20: bit 5) 8.00%, 5 (0x05: bit 0 2) 2.00%",
                  ("mask bytes: the commonest first, with their bits: " + top).c_str());
            const uint64_t none[256] = {};
            check(warp_mask_top_bytes(none, 0, 8) == "none", "mask bytes: none counted");
        }
        // The read-back's texels (the mask's nonzero share in the log).
        float v = -1;
        unsigned bytes = 0;
        const uint8_t r8[1] = {255};
        check(warp_mask_texel(DXGI_FORMAT_R8_UNORM, r8, v, bytes) && v == 1.0f && bytes == 1, "mask texel: R8_UNORM");
        const uint16_t r16 = 0x8000;
        check(warp_mask_texel(DXGI_FORMAT_R16_UNORM, reinterpret_cast<const uint8_t*>(&r16), v, bytes) && bytes == 2 &&
                  std::fabs(v - 0.50001f) < 1e-4f,
              "mask texel: R16_UNORM");
        const uint16_t half = 0x3800;  // 0.5
        check(warp_mask_texel(DXGI_FORMAT_R16_FLOAT, reinterpret_cast<const uint8_t*>(&half), v, bytes) && v == 0.5f &&
                  bytes == 2 && warp_half_to_float(0x3c00) == 1.0f && warp_half_to_float(0) == 0.0f,
              "mask texel: R16_FLOAT");
        const float f32 = 0.25f;
        check(warp_mask_texel(DXGI_FORMAT_R32_FLOAT, reinterpret_cast<const uint8_t*>(&f32), v, bytes) && v == 0.25f &&
                  bytes == 4,
              "mask texel: R32_FLOAT");
        const uint8_t rgba[4] = {51, 0, 0, 255};
        check(warp_mask_texel(DXGI_FORMAT_R8G8B8A8_UNORM, rgba, v, bytes) && v == 0.2f && bytes == 4,
              "mask texel: R8G8B8A8_UNORM's first channel");
        check(!warp_mask_texel(DXGI_FORMAT_BC1_UNORM, rgba, v, bytes), "mask texel: a format not decoded: said so");
    }
    {  // The focus view's place and share: unturned, a box over the middle half of the eye's tangents.
        const float rot[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        const float box[4] = {-0.5f, 0.5f, 0.25f, -0.25f};
        const Vec2 mid = warp_focus_uv(rot, box, 0, 0), corner = warp_focus_uv(rot, box, -0.5f, 0.25f);
        check(close_to(mid.x, 0.5, 1e-5) && close_to(mid.y, 0.5, 1e-5) && close_to(corner.x, 0, 1e-5) &&
                  close_to(corner.y, 0, 1e-5),
              "the focus view's uv from the eye's tangents");
        check(warp_focus_weight(mid, 0.2f) == 1 && warp_focus_weight({0.1f, 0.5f}, 0.2f) == 0.5f &&
                  warp_focus_weight({-0.1f, 0.5f}, 0.2f) == 0,
              "its share: all inside, ramped over the feather, none outside");
        const float turned[9] = {0.9950042f, 0, 0.0998334f, 0, 1, 0, -0.0998334f, 0, 0.9950042f};  // 0.1 rad about y
        const Vec2 t = warp_focus_uv(turned, box, 0, 0);
        check(std::fabs(t.x - 0.5f) > 0.05f, "a turned focus camera moves the eye's centre off the focus view's middle");
    }
    {  // Through the layer: framegen asked for in a game that isn't LMU: off, the runtime's wait as it is.
        static int waits = 0;
        next.WaitFrame = [](XrSession, const XrFrameWaitInfo*, XrFrameState* s) -> XrResult {
            ++waits;
            s->predictedDisplayTime = 1000 + waits * kPeriod;
            s->predictedDisplayPeriod = kPeriod;
            s->shouldRender = XR_TRUE;
            return XR_SUCCESS;
        };
        experiment.cpuSettings = true;
        experiment.framegen = true;
        XrFrameState s{XR_TYPE_FRAME_STATE};
        const XrResult r = layerWaitFrame(nullptr, nullptr, &s);
        check(XR_SUCCEEDED(r) && waits == 1 && s.predictedDisplayTime == 1000 + kPeriod,
              "the layer: not LMU, one runtime wait as it is");
        experiment.framegen = false;
    }
    {   // A runtime that shares a released swapchain image with its compositor (Varjo's): our output image read after
        // its release is black. The slot between's source (v4d3d11_submitted_image, what the warp reads) on a WARP
        // device whose fake runtime blackens every image released: a copy taken before the release on such a runtime
        // (auto, or forced by framegen_copy_before_release=1), the released image itself on any other (no copy).
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                     nullptr, &context))) {
            check(false, "copy before release: a WARP device");
            return test_result();
        }
        constexpr UINT kW = 64, kH = 32, kImages = 3;
        static ID3D11DeviceContext* blackContext = nullptr;
        static ID3D11RenderTargetView* rtvs[kImages] = {};
        static uint32_t releasing = 0;
        ComPtr<ID3D11Texture2D> images[kImages];
        ComPtr<ID3D11RenderTargetView> views[kImages];
        D3D11_TEXTURE2D_DESC desc{kW,
                                  kH,
                                  1,
                                  1,
                                  DXGI_FORMAT_R8G8B8A8_UNORM,
                                  {1, 0},
                                  D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                  0,
                                  0};
        for (UINT i = 0; i < kImages; ++i) {
            device->CreateTexture2D(&desc, nullptr, &images[i]);
            device->CreateRenderTargetView(images[i].Get(), nullptr, &views[i]);
            rtvs[i] = views[i].Get();
        }
        blackContext = context.Get();
        next.ReleaseSwapchainImage = [](XrSwapchain, const XrSwapchainImageReleaseInfo*) -> XrResult {
            const float black[4] = {0, 0, 0, 0};
            blackContext->ClearRenderTargetView(rtvs[releasing], black);  // the runtime has it now
            return XR_SUCCESS;
        };
        ComPtr<ID3D11Texture2D> staging;
        D3D11_TEXTURE2D_DESC sd = desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        device->CreateTexture2D(&sd, nullptr, &staging);
        const auto pixel = [&](ID3D11Texture2D* t) {
            context->CopyResource(staging.Get(), t);
            D3D11_MAPPED_SUBRESOURCE m{};
            uint32_t p = 0;
            if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                std::memcpy(&p, static_cast<const uint8_t*>(m.pData) + (kH / 2) * m.RowPitch + (kW / 2) * 4, 4);
                context->Unmap(staging.Get(), 0);
            }
            return p;  // R | G << 8 | B << 16 | A << 24
        };
        const XrSwapchain out = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x5150));
        const std::wstring ini = temp_path(L"sqvfr_framegen_copy_test.ini");
        struct Case {
            const char* runtime;
            bool shares;
            const wchar_t* key;  // framegen_copy_before_release (null: unset)
        };
        struct Seen {
            uint32_t pixel = 0;
            bool copy = false;  // the source isn't the chain's own image
            int outIndex = -1;  // v4d3d11_out_index of the source
            uint64_t copies = 0;
        };
        const auto run = [&](const Case& c) {
            DeleteFileW(ini.c_str());
            if (c.key) WritePrivateProfileStringW(L"experiment", L"framegen_copy_before_release", c.key, ini.c_str());
            framegen_configure(ini.c_str());
            experiment.framegen = true;  // (the decision's line is written with frame generation on)
            framegen_copy_for_runtime(c.runtime, c.shares);
            {
                std::lock_guard guard(v4d3d11.mutex);
                v4d3d11.outChain = out;
                v4d3d11.outImages.clear();
                for (UINT i = 0; i < kImages; ++i) v4d3d11.outImages.push_back(images[i].Get());
            }
            const float colour[4] = {0.2f, 0.6f, 0.4f, 1.0f};  // frame N, composed into image 1
            context->ClearRenderTargetView(rtvs[1], colour);
            releasing = 1;
            {
                std::lock_guard guard(v4d3d11.mutex);
                v4d3d11_release_output(1);
            }
            Seen seen;
            ID3D11Texture2D* source = nullptr;
            int64_t format = 0;
            if (v4d3d11_submitted_image(out, &source, &format) && source) {
                seen.pixel = pixel(source);
                seen.copy = source != images[1].Get();
                seen.outIndex = v4d3d11_out_index(source);
            }
            uint64_t failed = 0, bytes = 0;
            v4d3d11_framegen_copies(seen.copies, failed, bytes);
            std::lock_guard guard(v4d3d11.mutex);
            v4d3d11_framegen_copies_end();
            v4d3d11.outImages.clear();
            v4d3d11.outChain = XR_NULL_HANDLE;
            v4d3d11.outLast = UINT32_MAX;
            experiment.framegen = false;
            return seen;
        };
        const auto rgb = [](uint32_t p) { return p & 0xffffffu; };
        const uint32_t kColour = 51u | 153u << 8 | 102u << 16;
        const size_t logStart = read_text(simqvfr::log_file()).size();
        const Seen varjo = run({"Varjo OpenXR Runtime", true, nullptr});
        const std::string lines = read_text(simqvfr::log_file()).substr(logStart);
        const bool logged =
            lines.find(
                "framegen: the warp reads a copy taken before release (runtime Varjo OpenXR Runtime, which "
                "shares a released image with its compositor; [experiment] framegen_copy_before_release=auto)") !=
                std::string::npos &&
            lines.find("framegen: copy before release: the output's 64x32 image") != std::string::npos;
        const bool varjoOk = varjo.copy && rgb(varjo.pixel) == kColour && varjo.outIndex == 1 && varjo.copies == 1;
        char what[320];
        std::snprintf(
            what, sizeof(what),
            "framegen gate copy-before-release: runtime=Varjo source=%s pixel=0x%06x out_index=%d copies=%llu "
            "logged=%d -> %s",
            varjo.copy ? "copy" : "released", rgb(varjo.pixel), varjo.outIndex,
            static_cast<unsigned long long>(varjo.copies), logged ? 1 : 0,
            varjoOk && logged ? "PASS" : "CHECK (the warp's source isn't frame N as composed)");
        simqvfr::log_line(what);
        check(varjoOk && logged, what);
        const Seen forcedOff = run({"Varjo OpenXR Runtime", true, L"0"});
        const bool controlBlack = !forcedOff.copy && rgb(forcedOff.pixel) == 0 && forcedOff.copies == 0;
        std::snprintf(what, sizeof(what),
                      "framegen gate copy-before-release control: framegen_copy_before_release=0 source=released "
                      "pixel=0x%06x -> %s",
                      rgb(forcedOff.pixel),
                      controlBlack ? "FAIL as it must" : "CHECK (the released image wasn't black)");
        simqvfr::log_line(what);
        check(controlBlack, what);
        const Seen steam = run({"SteamVR/OpenXR", false, nullptr});
        check(!steam.copy && steam.copies == 0 && steam.outIndex == 1,
              "copy before release: another runtime reads the released image as before (no copy, no memory)");
        const Seen forcedOn = run({"SteamVR/OpenXR", false, L"1"});
        check(forcedOn.copy && rgb(forcedOn.pixel) == kColour && forcedOn.copies == 1,
              "copy before release: framegen_copy_before_release=1 copies on any runtime");
        DeleteFileW(ini.c_str());
        next.ReleaseSwapchainImage = nullptr;
        blackContext = nullptr;
        framegen_copy_for_runtime("", false);
    }
    // Native D3D12 geometric vectors + hybrid optical flow offline WARP gate: verifies 10 km static background,
    // cockpit headBox protection (0 px error), and moving textured car picked up by hybrid flow.
    check(simqvfr::d3d12_vectors::selftest_warp(),
          "d3d12_vectors WARP gate: 10 km background, cockpit headBox (0 px), and moving textured car hybrid flow");
    {  // Picture Perfect (bidirectional interpolation): mode parsing + depth-aware blend weights + shader compile.
        check(warp_mode_of(L"interpolate") == FramegenMode::Interpolate &&
                  warp_mode_of(L"INTERPOLATE") == FramegenMode::Interpolate &&
                  warp_mode_of(L"extrapolate") == FramegenMode::Extrapolate &&
                  warp_mode_of(L"copy") == FramegenMode::Copy &&
                  warp_mode_of(L"") == FramegenMode::Extrapolate &&
                  warp_mode_of(L"unknown") == FramegenMode::Extrapolate,
              "warp_mode_of parses interpolate, extrapolate, copy, and defaults safely");
        check(std::fabs(warp_interp_weight(20.0f, 20.0f, 1.25f) - 0.5f) < 1e-5f,
              "warp_interp_weight: matching depths blend 50/50");
        check(warp_interp_weight(100.0f, 10.0f, 1.25f) > 0.99f,
              "warp_interp_weight: trailing disocclusion (N farther than N-1) picks N (1.0)");
        check(warp_interp_weight(10.0f, 100.0f, 1.25f) < 0.01f,
              "warp_interp_weight: leading occlusion (N-1 farther than N) picks N-1 (0.0)");
        std::fflush(stdout);
        check(framegen_d3d12_native_selftest(),
              "framegen_d3d12_native_selftest: compiles vs, ps, push_ps, luma_ps, dist_ps, and interp_ps");
        std::fflush(stdout);
        unsigned hits = 0, misses = 0;
        framegen_d3d12_selftest_cache(!GetEnvironmentVariableW(L"SQVFR_VERIFY_NO_CACHE", nullptr, 0), hits, misses);
        check(framegen_d3d12_native_interp_warp_selftest(),
              "framegen_d3d12_native_interp_warp_selftest: pixel-level WARP gate (13 VR driving scenarios)");
        std::fflush(stdout);
        check(framegen_d3d12_native_extrap_warp_selftest(),
              "framegen_d3d12_native_extrap_warp_selftest: pixel-level WARP gate (extrapolation VR driving scenarios)");
        std::fflush(stdout);
        check(framegen_d3d11_interp_warp_selftest(),
              "framegen_d3d11_interp_warp_selftest: D3D11 pixel-level WARP gate (8 VR driving + LMU HUD mask scenarios)");
        std::fflush(stdout);
    }
    {  // The native warp's fence wait after one that timed out: that value's late signal is left on the shared event; the
        // next wait still waits to its own value (it ended at once before, a skipped frame on a loaded GPU).
        bool stale = false, waited = false;
        const bool setUp = framegen_d3d12_fence_wait_selftest(stale, waited);
        std::printf("framegen gate fence wait: timed_out_first=%d stale_wake=%d next_waited=%d -> %s\n", setUp ? 1 : 0,
                    stale ? 1 : 0, waited ? 1 : 0, setUp && stale && waited ? "PASS" : "CHECK");
        std::printf("framegen gate fence wait control: the stale wake present=%d (the old wait ended on it) -> %s\n",
                    stale ? 1 : 0, stale ? "FAIL as it must" : "CHECK (no stale wake: nothing tested)");
        check(setUp && stale && waited,
              "fence wait: a stale wake from a timed-out wait doesn't end the next wait early");
    }
    {  // A loaded PC: every fence wait of the two WARP gates shorter than the GPU's work (slice 0). Both still exact: they
        // wait on. The old rule (one 5 s wait, then on) reset the allocator under the list in flight on such a PC (its
        // first draw alone took 4.1 s): an access violation on WARP's thread.
        const uint32_t past0 = framegen_d3d12_selftest_past_slice();
        framegen_d3d12_selftest_slice_ms(0);
        const bool interp = framegen_d3d12_native_interp_warp_selftest();
        const bool extrap = framegen_d3d12_native_extrap_warp_selftest();
        framegen_d3d12_selftest_slice_ms(5000);
        const uint32_t past = framegen_d3d12_selftest_past_slice() - past0;
        std::printf("framegen gate selftest slow gpu: slice_ms=0 interp=%d extrap=%d waits_past_slice=%u -> %s\n",
                    interp ? 1 : 0, extrap ? 1 : 0, past, interp && extrap && past > 0 ? "PASS" : "CHECK");
        std::printf(
            "framegen gate selftest slow gpu control: waits the old rule would have gone on from with the list in "
            "flight=%u -> %s\n",
            past, past > 0 ? "FAIL as it must" : "CHECK (the slow path not taken)");
        check(interp && extrap && past > 0,
              "WARP gates on a slow GPU: every wait past its slice waited on, both gates exact, nothing reused in "
              "flight");
        std::fflush(stdout);
    }
    {  // A native session's end with its warp queue's work still on the GPU (held on a fence): its objects are kept,
        // not freed under the GPU; a chain's end keeps the slot's inputs; a later start gets a state of its own, a
        // finished end frees, and the kept states stop at their cap and go once the work is done.
        NativeShutdownSelftest r;
        const bool ran = framegen_d3d12_native_shutdown_selftest(true, r);
        const bool kept = ran && r.queueRefsAfterEnd > 0 && r.keptAfterEnd == 1;
        const bool inputs = ran && r.inputsKept == 1 && r.inputRefsAfterRelease > 0;
        const bool normal = ran && r.restartFresh && r.normalQueueRefsAfterEnd == 0;
        const bool capped = ran && r.capRefused && r.keptAtCap >= 1;
        const bool freed = ran && r.keptAfterDone == 0 && r.queueRefsAfterDone == 0 && r.inputRefsAfterDone == 0;
        std::printf(
            "framegen gate native end held: queue_refs_after_end=%d kept=%d inputs_kept=%zu input_refs=%d "
            "restart_fresh=%d normal_end_queue_refs=%d cap_refused=%d kept_at_cap=%d kept_after_done=%d "
            "queue_refs_after_done=%d input_refs_after_done=%d -> %s\n",
            r.queueRefsAfterEnd, r.keptAfterEnd, r.inputsKept, r.inputRefsAfterRelease, r.restartFresh ? 1 : 0,
            r.normalQueueRefsAfterEnd, r.capRefused ? 1 : 0, r.keptAtCap, r.keptAfterDone, r.queueRefsAfterDone,
            r.inputRefsAfterDone, kept && inputs && normal && capped && freed ? "PASS" : "CHECK");
        NativeShutdownSelftest c;
        const bool controlRan = framegen_d3d12_native_shutdown_selftest(false, c);
        std::printf(
            "framegen gate native end held control: old rule (freed after the wait either way) "
            "queue_refs_after_end=%d kept=%d -> %s\n",
            c.queueRefsAfterEnd, c.keptAfterEnd,
            controlRan && c.queueRefsAfterEnd == 0 && c.keptAfterEnd == 0 ? "FAIL as it must"
                                                                          : "CHECK (the old rule kept it)");
        check(kept, "native end held: the queue's objects kept, not freed under the GPU");
        check(inputs, "chain end held: the slot's inputs kept until the list is done");
        check(normal, "native end done: a restarted session gets its own state, freed at its end");
        check(capped, "native end held: starts refused at the kept cap");
        check(freed, "native end held: kept states freed once their work is done");
        check(controlRan && c.queueRefsAfterEnd == 0 && c.keptAfterEnd == 0,
              "native end held control: the old rule freed the queue under its work");
        std::fflush(stdout);
    }
    {  // The native warp's fence wait after one that timed out: that value's late signal is left on the shared event; the
        // next wait still waits to its own value (it ended at once before, a skipped frame on a loaded GPU).
        bool stale = false, waited = false;
        const bool setUp = framegen_d3d12_fence_wait_selftest(stale, waited);
        std::printf("framegen gate fence wait: timed_out_first=%d stale_wake=%d next_waited=%d -> %s\n", setUp ? 1 : 0,
                    stale ? 1 : 0, waited ? 1 : 0, setUp && stale && waited ? "PASS" : "CHECK");
        std::printf("framegen gate fence wait control: the stale wake present=%d (the old wait ended on it) -> %s\n",
                    stale ? 1 : 0, stale ? "FAIL as it must" : "CHECK (no stale wake: nothing tested)");
        check(setUp && stale && waited,
              "fence wait: a stale wake from a timed-out wait doesn't end the next wait early");
    }
    {  // A loaded PC: every fence wait of the two WARP gates shorter than the GPU's work (slice 0). Both still exact: they
        // wait on. The old rule (one 5 s wait, then on) reset the allocator under the list in flight on such a PC (its
        // first draw alone took 4.1 s): an access violation on WARP's thread.
        const uint32_t past0 = framegen_d3d12_selftest_past_slice();
        framegen_d3d12_selftest_slice_ms(0);
        const bool interp = framegen_d3d12_native_interp_warp_selftest();
        const bool extrap = framegen_d3d12_native_extrap_warp_selftest();
        framegen_d3d12_selftest_slice_ms(5000);
        const uint32_t past = framegen_d3d12_selftest_past_slice() - past0;
        std::printf("framegen gate selftest slow gpu: slice_ms=0 interp=%d extrap=%d waits_past_slice=%u -> %s\n",
                    interp ? 1 : 0, extrap ? 1 : 0, past, interp && extrap && past > 0 ? "PASS" : "CHECK");
        std::printf(
            "framegen gate selftest slow gpu control: waits the old rule would have gone on from with the list in "
            "flight=%u -> %s\n",
            past, past > 0 ? "FAIL as it must" : "CHECK (the slow path not taken)");
        check(interp && extrap && past > 0,
              "WARP gates on a slow GPU: every wait past its slice waited on, both gates exact, nothing reused in "
              "flight");
        std::fflush(stdout);
    }
    {  // A native session's end with its warp queue's work still on the GPU (held on a fence): its objects are kept,
        // not freed under the GPU; a chain's end keeps the slot's inputs; a later start gets a state of its own, a
        // finished end frees, and the kept states stop at their cap and go once the work is done.
        NativeShutdownSelftest r;
        const bool ran = framegen_d3d12_native_shutdown_selftest(true, r);
        const bool kept = ran && r.queueRefsAfterEnd > 0 && r.keptAfterEnd == 1;
        const bool inputs = ran && r.inputsKept == 1 && r.inputRefsAfterRelease > 0;
        const bool normal = ran && r.restartFresh && r.normalQueueRefsAfterEnd == 0;
        const bool capped = ran && r.capRefused && r.keptAtCap >= 1;
        const bool freed = ran && r.keptAfterDone == 0 && r.queueRefsAfterDone == 0 && r.inputRefsAfterDone == 0;
        std::printf(
            "framegen gate native end held: queue_refs_after_end=%d kept=%d inputs_kept=%zu input_refs=%d "
            "restart_fresh=%d normal_end_queue_refs=%d cap_refused=%d kept_at_cap=%d kept_after_done=%d "
            "queue_refs_after_done=%d input_refs_after_done=%d -> %s\n",
            r.queueRefsAfterEnd, r.keptAfterEnd, r.inputsKept, r.inputRefsAfterRelease, r.restartFresh ? 1 : 0,
            r.normalQueueRefsAfterEnd, r.capRefused ? 1 : 0, r.keptAtCap, r.keptAfterDone, r.queueRefsAfterDone,
            r.inputRefsAfterDone, kept && inputs && normal && capped && freed ? "PASS" : "CHECK");
        NativeShutdownSelftest c;
        const bool controlRan = framegen_d3d12_native_shutdown_selftest(false, c);
        std::printf(
            "framegen gate native end held control: old rule (freed after the wait either way) "
            "queue_refs_after_end=%d kept=%d -> %s\n",
            c.queueRefsAfterEnd, c.keptAfterEnd,
            controlRan && c.queueRefsAfterEnd == 0 && c.keptAfterEnd == 0 ? "FAIL as it must"
                                                                          : "CHECK (the old rule kept it)");
        check(kept, "native end held: the queue's objects kept, not freed under the GPU");
        check(inputs, "chain end held: the slot's inputs kept until the list is done");
        check(normal, "native end done: a restarted session gets its own state, freed at its end");
        check(capped, "native end held: starts refused at the kept cap");
        check(freed, "native end held: kept states freed once their work is done");
        check(controlRan && c.queueRefsAfterEnd == 0 && c.keptAfterEnd == 0,
              "native end held control: the old rule freed the queue under its work");
        std::fflush(stdout);
    }
    unsigned hits = 0, misses = 0;
    framegen_d3d12_selftest_cache(false, hits, misses);
    const bool cold = GetEnvironmentVariableW(L"SQVFR_VERIFY_NO_CACHE", nullptr, 0) != 0;
    const bool reused = cold ? hits == 0 && misses >= 4 : hits >= 3 && misses == 1;
    std::printf("framegen gate WARP bytecode: mode=%s hits=%u misses=%u -> %s\n", cold ? "cold" : "reuse", hits,
                misses, reused ? "PASS" : "CHECK");
    check(reused, "WARP bytecode: all six shaders reused only in an enabled self-test run");
    return test_result();
}
