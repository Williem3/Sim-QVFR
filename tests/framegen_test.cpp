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
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "layer/framegen.h"
#include "layer/framegen_warp.h"
#include "engine/dlss_views_shaders.h"

#include <d3dcompiler.h>
#include "layer/layer.h"
#include "layer/framegen_presenter.h"
#include "engine/hook_threads.h"
#include <chrono>
#include <thread>
#include <atomic>
#include "test_util.h"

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
};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // The guards, in order.
        FramegenGuards g;
        check(framegen_block(g) == FramegenBlock::Off, "off when not asked for");
        g.wanted = true;
        check(framegen_block(g) == FramegenBlock::BaselineRun, "off in a baseline run");
        g.cpuSettings = true;
        check(framegen_block(g) == FramegenBlock::NotLmu, "off in a game other than LMU");
        g.lmu = true;
        check(framegen_block(g) == FramegenBlock::NotComposited, "off without the layer's composition");
        g.composited = true;
        g.nativeQuad = g.turbo = g.frameGeneration = g.vectorXr = g.chained = g.otherThread = g.failed = true;
        g.automaticIdle = true;
        check(framegen_block(g) == FramegenBlock::NativeQuad, "off under native quad views");
        g.nativeQuad = false;
        check(framegen_block(g) == FramegenBlock::Turbo, "off with turbo mode");
        g.turbo = false;
        check(framegen_block(g) == FramegenBlock::FrameGeneration, "off with Cheeky's frame generation");
        g.frameGeneration = false;
        check(framegen_block(g) == FramegenBlock::VectorXr, "off with VectorXR's frame generation");
        g.vectorXr = false;
        check(framegen_block(g) == FramegenBlock::Chained, "off with chained structures");
        g.chained = false;
        check(framegen_block(g) == FramegenBlock::OtherThread, "off with the wait on another thread");
        g.otherThread = false;
        g.automaticIdle = true;
        check(framegen_block(g) == FramegenBlock::AutomaticIdle, "idle while Automatic finds the full rate held");
        g.automaticIdle = false;
        check(framegen_block(g) == FramegenBlock::Failed, "off after the generated frames failed");
        g.failed = false;
        check(framegen_block(g) == FramegenBlock::None, "armed otherwise");
        check(std::string(framegen_log_line(FramegenBlock::Turbo)) == "framegen: off (turbo mode is on)" &&
                  std::string(framegen_log_line(FramegenBlock::None)).rfind("framegen: on", 0) == 0,
              "the log lines");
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
    {  // A still pixel stays at once (the shader's early way out): the same as the gather from it would.
        const auto push = [](Vec2 p) { return p.x < 10 ? Vec2{0.01f, 0} : Vec2{8, 0}; };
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
                  compiles(kWarpShader, sizeof(kWarpShader) - 1, "push_ps", "ps_5_0"),
              "the warp's shaders compile");
        check(compiles(simqvfr::kFramegenVectorsShader, sizeof(simqvfr::kFramegenVectorsShader) - 1, "ps", "ps_5_0"),
              "frame generation's vectors' shader compiles");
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
        {  // A heavy game (work 12 ms of a 13.9 ms refresh, over the 75% target): stays at 2x.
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
        {  // The headroom's edges: at 10% the full rate with a need of 12 ms of 13.9; at 50% not with 8 ms, yes with 6.
            FramegenAutomatic a;
            a.headroomShare = 0.10;
            int64_t now = 0;
            int sw = 0;
            drive(a, now, 72 * 10, P, 12'000'000, 9'000'000, sw);
            check(a.mode() == FramegenAutomatic::Mode::Full, "Automatic, 10% headroom: a need of 12 ms of 13.9 is the full rate");
            FramegenAutomatic b;
            b.headroomShare = 0.50;
            now = 0, sw = 0;
            drive(b, now, 72 * 10, P, 8'000'000, 8'000'000, sw);
            check(b.mode() == FramegenAutomatic::Mode::TwoX, "Automatic, 50% headroom: 8 ms of 13.9 stays at 2x");
            drive(b, now, 72 * 10, P, 6'000'000, 6'000'000, sw);
            check(b.mode() == FramegenAutomatic::Mode::Full, "Automatic, 50% headroom: 6 ms is the full rate");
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
    {  // Adaptive fill's spike: the presenter's thread owns a fake runtime's frame loop (5 ms slots, real clock); the game
       // runs beside it at about 6 ms a frame, now and then 12. Every slot begun is ended, display times only move on,
       // the game never runs ahead of the slots, late game frames become fills.
        using namespace std::chrono;
        const auto clockNs = [] { return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count(); };
        FramegenPresenter p{clockNs};
        std::mutex m;
        std::vector<XrTime> shown;
        int waits = 0, begins = 0, ends = 0, violations = 0;
        bool waited = false, begun = false;
        int64_t next = clockNs() + 5'000'000;
        FramegenPresenter::Runtime rt;
        rt.wait = [&](XrFrameState& s) {
            std::this_thread::sleep_until(steady_clock::time_point(nanoseconds(next)));
            std::lock_guard g(m);
            violations += waited ? 1 : 0;
            waited = true;
            ++waits;
            s.predictedDisplayTime = next + 10'000'000;
            s.predictedDisplayPeriod = 5'000'000;
            s.shouldRender = XR_TRUE;
            next += 5'000'000;
            return XR_SUCCESS;
        };
        rt.begin = [&] {
            std::lock_guard g(m);
            violations += waited ? 0 : 1;
            waited = false;
            begun = true;
            ++begins;
            return XR_SUCCESS;
        };
        DWORD startedOn = 0, endedOn = 0;
        rt.started = [&] { startedOn = GetCurrentThreadId(); };
        rt.end = [&](const std::shared_ptr<void>&, XrTime t) {
            std::lock_guard g(m);
            endedOn = GetCurrentThreadId();
            violations += begun ? 0 : 1;
            begun = false;
            ++ends;
            shown.push_back(t);
            return XR_SUCCESS;
        };
        p.start(rt);
        int gameFrames = 0;
        XrTime lastGameTime = 0;
        bool gameOrdered = true;
        for (int i = 0; i < 60; ++i) {
            XrFrameState s{XR_TYPE_FRAME_STATE};
            if (!p.game_wait(s))
                break;
            gameOrdered &= s.predictedDisplayTime > lastGameTime;
            lastGameTime = s.predictedDisplayTime;
            std::this_thread::sleep_for(milliseconds(i % 10 == 5 ? 12 : 6));
            p.game_end(std::make_shared<int>(i));
            ++gameFrames;
        }
        p.stop();
        const FramegenPresenter::Stats st = p.take_stats();
        bool increasing = true;
        for (size_t i = 1; i < shown.size(); ++i)
            increasing &= shown[i] > shown[i - 1];
        std::printf("     presenter: %llu slots (%llu real, %llu fills, %llu empty), %d game frames, %d violations\n",
                    static_cast<unsigned long long>(st.slots), static_cast<unsigned long long>(st.real),
                    static_cast<unsigned long long>(st.fills), static_cast<unsigned long long>(st.empty), gameFrames,
                    violations);
        check(violations == 0 && waits >= begins && begins == ends && increasing,
              "presenter: the runtime saw wait, begin, end in order from its thread, display times only moving on");
        check(gameFrames == 60 && gameOrdered, "presenter: the game ran beside it, each frame for a later slot");
        check(st.real + st.fills + st.empty == st.slots && st.real > 0 && st.fills > 0,
              "presenter: every slot ended with a game frame or a fill (the game slower than the slots)");
        check(!p.running(), "presenter: stopped and joined");
        check(startedOn != 0 && startedOn == endedOn && startedOn != GetCurrentThreadId(),
              "presenter: its started call ran first on its own thread (the layer notes it for the hooks' gate)");
    }
    {  // The D3D11 hooks' thread gate (engine/hook_threads.h; the framegen20 crash): a hook's own state (here a plain,
       // non-atomic count, as the held blend state is) written by the game's thread only while the presenter runs; with
       // no gate (every other mode) nothing passes through, from any thread.
        namespace ht = simqvfr::hook_threads;
        constexpr int kSlot = ht::kLmu + 24;  // LMU's OMSetBlendState
        ht::name(kSlot, "OMSetBlendState");
        uint64_t tracked = 0;  // the hook's state: not thread-safe
        std::atomic<uint64_t> passed{0};
        const auto hook = [&] {
            if (ht::pass_through(kSlot))
                passed.fetch_add(1);
            else
                ++tracked;
        };
        bool ungated = true;
        std::thread([&] { ungated = !ht::pass_through(kSlot); }).join();
        check(ungated && !ht::gated(), "hooks' gate: off by default, another thread's calls tracked as before");

        ht::open(GetCurrentThreadId());
        constexpr int kCalls = 200000;
        std::thread presenterThread([&] {
            ht::set_presenter(GetCurrentThreadId());
            for (int i = 0; i < kCalls; ++i)
                hook();
            const ht::Ours ours;  // the layer's own state guard: passed through, not counted
            for (int i = 0; i < 100; ++i)
                hook();
        });
        std::thread otherThread([&] {
            for (int i = 0; i < 1000; ++i)
                hook();
        });
        for (int i = 0; i < kCalls; ++i)
            hook();
        presenterThread.join();
        otherThread.join();
        std::string methods;
        uint64_t fromPresenter = 0, fromOthers = 0;
        ht::take(methods, fromPresenter, fromOthers);
        std::printf("     hooks' gate: %llu tracked, %llu passed (%s)\n", static_cast<unsigned long long>(tracked),
                    static_cast<unsigned long long>(passed.load()), methods.c_str());
        check(tracked == kCalls && passed == kCalls + 100 + 1000,
              "hooks' gate: the game's calls tracked, every other thread's passed through");
        check(fromPresenter == kCalls && fromOthers == 1000 && methods == "OMSetBlendState 200000/1000",
              "hooks' gate: counted per method, the presenter's apart, the layer's own not at all");
        ht::close();
        ht::set_presenter(0);
        ungated = true;
        std::thread([&] { ungated = !ht::pass_through(kSlot); }).join();
        check(ungated && !ht::gated(), "hooks' gate: closed with the presenter, every thread tracked again");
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
    return test_result();
}
