// Offline check of frame generation's pacing (layer/framegen.h) against a fake runtime on a virtual clock that keeps
// OpenXR's rules: its xrWaitFrame needs the previous frame begun and holds until the next slot's wake-up (a late
// caller gets the next slot it can still make); xrBeginFrame needs a wait before it; xrEndFrame needs a begin. A game
// that needs 1.3 display periods a frame gets every other slot, the layer the ones between (every slot filled, each
// once, in order); one that needs 2.6 misses them (passed through, nothing generated); a mix of the two; the
// runtime's errors (its first wait, its begin, the generated frame's end: off after three in a row); shouldRender
// false; disarmed; the guards' order. Then the layer's own xrWaitFrame with [experiment] framegen=1 in a game that
// isn't LMU: the runtime's wait as it is.
#include <cstdio>
#include <string>
#include <vector>

#include "layer/framegen.h"
#include "layer/layer.h"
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

    XrResult wait(XrFrameState& s) {
        ++waits;
        if (waited)
            ++violations;  // a wait with the previous frame not begun
        if (waits == failWait)
            return XR_ERROR_SESSION_LOST;
        int64_t j = lastSlot + 1;
        while (now > j * kPeriod + kPeriod / 2)  // too late for that slot's frame
            ++j;
        now = std::max(now, j * kPeriod);
        lastSlot = j;
        waited = true;
        s.predictedDisplayTime = j * kPeriod + 2 * kPeriod;
        s.predictedDisplayPeriod = kPeriod;
        s.shouldRender = shouldRender ? XR_TRUE : XR_FALSE;
        return XR_SUCCESS;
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

    Run() {
        calls.wait = [this](XrFrameState& s) { return rt.wait(s); };
        calls.begin = [this] { return rt.begin(); };
        calls.endGenerated = [this](XrTime t) {
            rt.now += 300'000;  // the copy
            return rt.end(t, true);
        };
    }
    // One game frame: its xrWaitFrame through the pacer, then its begin, `workNs` of work, its end.
    void frame(int64_t workNs, bool armed = true) {
        XrFrameState s{XR_TYPE_FRAME_STATE};
        FramegenPacer::Waited w;
        const XrResult r = pacer.wait(armed, calls, s, w);
        kinds.push_back(w.kind);
        if (XR_FAILED(r)) {
            ++gameErrors;
            return;
        }
        if (XR_FAILED(rt.begin())) {
            ++gameErrors;
            return;
        }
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
