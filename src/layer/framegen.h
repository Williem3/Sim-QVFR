// Frame generation 2x, phase 1 ([experiment] framegen=1): the game held at half the headset's refresh, the layer
// filling every other display slot itself. Phase 1 is pacing only: the "generated" frame is the last real frame's
// output again (copied into a swapchain of the layer's own), with the real frame's poses and FOVs, so the runtime's
// own reprojection turns it with the head. Phase 2 warps it.
//
// After the game's xrEndFrame for real frame N (submitted as always) the layer keeps what it submitted. The runtime's
// xrWaitFrame for the slot between starts early, on a worker of the layer's, as soon as the game's xrBeginFrame for N
// returned (OpenXR lets the next wait start once the frame is begun), so it returns at that slot's own wake-up with its
// display time even when the game's frame runs past it. At the game's next xrWaitFrame (after its xrEndFrame) the
// layer joins that wait, runs the runtime's xrBeginFrame and xrEndFrame for the slot between (frame N's image at the
// slot's display time; begun after the game's end, late when the game's frame ran long), then the runtime's
// xrWaitFrame again on the game's thread, whose state the game gets: the game's xrBeginFrame and xrEndFrame are that
// second slot's. The runtime always sees wait, begin, end in order: the early wait is the only one in flight, and no
// frame is begun before the one before it ended. A wait for the slot between with no early one pending (right after
// arming, or after an error) runs inline on the game's thread, as in the first spike.
//
// FramegenPacer is that state machine, apart from the layer (tests/framegen_test.cpp runs it against a fake runtime):
// - real_ended(): the game's xrEndFrame went to the runtime; `kept`: the layer kept a copy of it to show again.
// - began(): the game's xrBeginFrame succeeded: armed, the early wait for the slot after starts.
// - wait(): the game's xrWaitFrame. Armed with a kept frame: the slot between filled, then the game's own wait.
//   Otherwise the runtime's wait as it is (Kind::Real) or the early wait's state (Kind::Joined). Not generated (the
//   runtime's first state given to the game): its shouldRender false, a display time past the slot right after the
//   kept frame's (a missed slot: the game was too slow for it), or the runtime's xrBeginFrame failed.
// - drain(): xrEndSession: a pending early wait joined, nothing kept. drop(): the kept frame forgotten.
// After kFailLimit generated frames in a row fail at the runtime's xrEndFrame the pacer gives up for the session
// (gave_up(); FramegenBlock::Failed).
#pragma once

#include <cstdint>
#include <functional>

#include "xr.h"

namespace simqvfr::layer {

// Why frame generation isn't armed this frame (None: armed).
enum class FramegenBlock {
    None,
    Off,              // [experiment] framegen=0
    BaselineRun,      // a baseline or log-only run: the game's frame pacing left as it is
    NotLmu,           // phase 1 is Le Mans Ultimate's only
    NotComposited,    // not QVFR on the layer-composited path (views4, D3D11 composition, separate views)
    NativeQuad,       // native quad views: the runtime composes the four views itself
    Turbo,            // [cpu] turbo: its own wait on a worker and this pacing can't share the frame loop
    FrameGeneration,  // Cheeky's frame generation (fg=1)
    VectorXr,         // VectorXR's frame generation: its layer loaded, or xrEndFrame outnumbering xrBeginFrame
    Chained,          // the game chains structures into xrWaitFrame
    OtherThread,      // the game waits on another thread than it ends frames on (the copy needs its D3D11 context)
    Failed,           // the generated frames failed at the runtime: off for the session
};

struct FramegenGuards {
    bool wanted = false;
    bool cpuSettings = false;
    bool lmu = false;
    bool composited = false;
    bool nativeQuad = false;
    bool turbo = false;
    bool frameGeneration = false;
    bool vectorXr = false;
    bool chained = false;
    bool otherThread = false;
    bool failed = false;
};

inline FramegenBlock framegen_block(const FramegenGuards& g) {
    if (!g.wanted)
        return FramegenBlock::Off;
    if (!g.cpuSettings)
        return FramegenBlock::BaselineRun;
    if (!g.lmu)
        return FramegenBlock::NotLmu;
    if (!g.composited)
        return FramegenBlock::NotComposited;
    if (g.nativeQuad)
        return FramegenBlock::NativeQuad;
    if (g.turbo)
        return FramegenBlock::Turbo;
    if (g.frameGeneration)
        return FramegenBlock::FrameGeneration;
    if (g.vectorXr)
        return FramegenBlock::VectorXr;
    if (g.chained)
        return FramegenBlock::Chained;
    if (g.otherThread)
        return FramegenBlock::OtherThread;
    if (g.failed)
        return FramegenBlock::Failed;
    return FramegenBlock::None;
}

inline const char* framegen_log_line(FramegenBlock b) {
    switch (b) {
    case FramegenBlock::None: return "framegen: on (2x: the game at half the refresh, the layer fills the slots between "
                                     "with its last frame)";
    case FramegenBlock::Off: return "framegen: off";
    case FramegenBlock::BaselineRun: return "framegen: off (a baseline or log-only run)";
    case FramegenBlock::NotLmu: return "framegen: off (Le Mans Ultimate only for now)";
    case FramegenBlock::NotComposited: return "framegen: off (not QVFR composed by the layer)";
    case FramegenBlock::NativeQuad: return "framegen: off (native quad views: the runtime composes the views)";
    case FramegenBlock::Turbo: return "framegen: off (turbo mode is on)";
    case FramegenBlock::FrameGeneration: return "framegen: off (Cheeky's frame generation is on)";
    case FramegenBlock::VectorXr: return "framegen: off (VectorXR frame generation)";
    case FramegenBlock::Chained: return "framegen: off (the game chains structures into xrWaitFrame)";
    case FramegenBlock::OtherThread: return "framegen: off (the game waits for frames on another thread than it ends them)";
    case FramegenBlock::Failed: return "framegen: off for this session (the generated frames failed at the runtime)";
    }
    return "framegen: off";
}

class FramegenPacer {
public:
    struct Runtime {
        std::function<XrResult(XrFrameState& state)> wait;  // the runtime's xrWaitFrame (type set, next null)
        std::function<XrResult()> begin;                    // the runtime's xrBeginFrame
        // The kept frame copied and submitted at `displayTime` (the runtime's xrEndFrame's result).
        std::function<XrResult(XrTime displayTime)> endGenerated;
        // The runtime's xrWaitFrame started off the game's thread (unset: every wait inline), and joined: its result,
        // its state, and when (the clock's ns) the runtime returned it.
        std::function<void()> startWait;
        std::function<XrResult(XrFrameState& state, int64_t& returnedNs)> joinWait;
    };
    using Clock = std::function<int64_t()>;  // monotonic, nanoseconds
    static constexpr int kFailLimit = 3;

    enum class Kind {
        Real,         // the runtime's wait as it is (not armed, or nothing kept)
        Joined,       // the early wait's state given to the game (nothing kept, or disarmed meanwhile)
        Generated,    // the slot between filled; the game got the runtime's next wait
        Missed,       // the game was too slow for the slot after its frame: the runtime's state given to the game
        PassThrough,  // shouldRender false, an error, or the runtime's begin failed: its state (or error) to the game
    };
    struct Waited {
        Kind kind = Kind::Real;
        bool early = false;                     // the slot between's wait was the early one
        XrResult generatedResult = XR_SUCCESS;  // Generated: the runtime's xrEndFrame for the slot between
        int64_t firstWaitNs = 0;   // the game held for the slot between's wait (inline, or joining the early one)
        int64_t lateNs = 0;        // Generated: from that wait's return to the slot's xrBeginFrame
        int64_t beginNs = 0;       // Generated: the runtime's xrBeginFrame
        int64_t endNs = 0;         // Generated: the copy and the runtime's xrEndFrame
        int64_t secondWaitNs = 0;  // Generated: the runtime's wait for the game's slot
        XrTime generatedTime = 0;  // Generated: the slot between's display time
    };
    struct Stats {
        uint64_t real = 0, generated = 0, missed = 0, passThrough = 0, failed = 0, unkept = 0, early = 0, joined = 0;
        uint64_t intervals = 0;
        int64_t intervalNs = 0, intervalMaxNs = 0;  // the game's xrEndFrame to xrEndFrame
        // Over the slots between submitted (generated or failed): summed, and the longest.
        int64_t firstWaitNs = 0, secondWaitNs = 0;
        int64_t lateNs = 0, lateMaxNs = 0, beginNs = 0, beginMaxNs = 0, endNs = 0, endMaxNs = 0;
    };

    explicit FramegenPacer(Clock clock) : clock_(std::move(clock)) {}

    // The game's xrEndFrame for real frame N went to the runtime (`result`), its display time `displayTime`; `kept`:
    // a copy of it is ready to be shown again.
    void real_ended(XrResult result, XrTime displayTime, bool kept) {
        const int64_t now = clock_();
        if (lastEndNs_) {
            const int64_t d = now - lastEndNs_;
            ++stats_.intervals;
            stats_.intervalNs += d;
            if (d > stats_.intervalMaxNs)
                stats_.intervalMaxNs = d;
        }
        lastEndNs_ = now;
        if (XR_FAILED(result)) {
            kept_ = false;
            return;
        }
        ++stats_.real;
        if (!kept)
            ++stats_.unkept;
        kept_ = kept;
        lastRealTime_ = displayTime;
    }

    // The game's xrBeginFrame succeeded: armed, the early wait for the slot after this frame's starts.
    void began(bool armed, const Runtime& rt) {
        if (!armed || pending_ || failedOut_ || !rt.startWait || !rt.joinWait)
            return;
        rt.startWait();
        pending_ = true;
    }

    XrResult wait(bool armed, const Runtime& rt, XrFrameState& state, Waited& out) {
        out = {};
        if (pending_) {
            pending_ = false;
            const int64_t t0 = clock_();
            XrFrameState first{XR_TYPE_FRAME_STATE};
            int64_t returned = 0;
            const XrResult r = rt.joinWait(first, returned);
            out.firstWaitNs = clock_() - t0;
            out.early = true;
            if (XR_FAILED(r)) {
                kept_ = false;
                ++stats_.passThrough;
                out.kind = Kind::PassThrough;
                return r;
            }
            if (!armed || !kept_ || failedOut_) {
                kept_ = false;
                ++stats_.joined;
                out.kind = Kind::Joined;
                copy_state(first, state);
                return r;
            }
            kept_ = false;
            ++stats_.early;
            return fill(rt, first, returned, state, out);
        }
        if (!armed || !kept_ || failedOut_) {
            kept_ = false;
            out.kind = Kind::Real;
            return rt.wait(state);
        }
        kept_ = false;  // one slot between per real frame
        const int64_t t0 = clock_();
        XrFrameState first{XR_TYPE_FRAME_STATE};
        const XrResult r = rt.wait(first);
        const int64_t returned = clock_();
        out.firstWaitNs = returned - t0;
        if (XR_FAILED(r)) {
            out.kind = Kind::PassThrough;
            ++stats_.passThrough;
            return r;
        }
        return fill(rt, first, returned, state, out);
    }

    // xrEndSession: a pending early wait joined (its frame goes with the session), nothing kept. True: one was pending.
    bool drain(const Runtime& rt) {
        kept_ = false;
        if (!pending_)
            return false;
        pending_ = false;
        XrFrameState s{XR_TYPE_FRAME_STATE};
        int64_t returned = 0;
        rt.joinWait(s, returned);
        return true;
    }
    void drop() { kept_ = false; }
    // A new session: everything again, the failures too (drain() first).
    void reset() {
        kept_ = failedOut_ = pending_ = false;
        failsInRow_ = 0;
        lastEndNs_ = 0;
        lastRealTime_ = 0;
    }
    bool kept() const { return kept_; }
    bool pending() const { return pending_; }
    bool gave_up() const { return failedOut_; }
    const Stats& stats() const { return stats_; }
    Stats take_stats() {
        const Stats s = stats_;
        stats_ = {};
        return s;
    }

private:
    static void copy_state(const XrFrameState& from, XrFrameState& to) {
        to.predictedDisplayTime = from.predictedDisplayTime;
        to.predictedDisplayPeriod = from.predictedDisplayPeriod;
        to.shouldRender = from.shouldRender;
    }
    static void add(int64_t v, int64_t& sum, int64_t& max) {
        sum += v;
        if (v > max)
            max = v;
    }

    // The slot between (the runtime's state `first`, returned at `returnedNs`) filled with the kept frame, then the
    // game's own wait; or `first` given to the game.
    XrResult fill(const Runtime& rt, const XrFrameState& first, int64_t returnedNs, XrFrameState& state, Waited& out) {
        const XrDuration period = first.predictedDisplayPeriod;
        if (!first.shouldRender) {
            ++stats_.passThrough;
            out.kind = Kind::PassThrough;
            copy_state(first, state);
            return XR_SUCCESS;
        }
        // The slot right after the kept frame's (within half a period); later, the game was too slow for it.
        if (period > 0 && first.predictedDisplayTime - lastRealTime_ > period + period / 2) {
            ++stats_.missed;
            out.kind = Kind::Missed;
            copy_state(first, state);
            return XR_SUCCESS;
        }
        const int64_t t1 = clock_();
        out.lateNs = t1 > returnedNs ? t1 - returnedNs : 0;
        const XrResult b = rt.begin();
        const int64_t t2 = clock_();
        if (XR_FAILED(b)) {
            // The runtime saw a wait and no begin: the game's xrBeginFrame is that frame's.
            ++stats_.passThrough;
            out.kind = Kind::PassThrough;
            copy_state(first, state);
            return XR_SUCCESS;
        }
        out.beginNs = t2 - t1;
        out.generatedResult = rt.endGenerated(first.predictedDisplayTime);
        out.generatedTime = first.predictedDisplayTime;
        const int64_t t3 = clock_();
        out.endNs = t3 - t2;
        if (XR_FAILED(out.generatedResult)) {
            ++stats_.failed;
            if (++failsInRow_ >= kFailLimit)
                failedOut_ = true;
        } else {
            failsInRow_ = 0;
            ++stats_.generated;
        }
        const XrResult second = rt.wait(state);
        out.secondWaitNs = clock_() - t3;
        out.kind = Kind::Generated;
        stats_.firstWaitNs += out.firstWaitNs;
        stats_.secondWaitNs += out.secondWaitNs;
        add(out.lateNs, stats_.lateNs, stats_.lateMaxNs);
        add(out.beginNs, stats_.beginNs, stats_.beginMaxNs);
        add(out.endNs, stats_.endNs, stats_.endMaxNs);
        return second;
    }

    Clock clock_;
    bool kept_ = false;
    bool pending_ = false;  // an early wait started and not joined
    bool failedOut_ = false;
    int failsInRow_ = 0;
    int64_t lastEndNs_ = 0;
    XrTime lastRealTime_ = 0;
    Stats stats_;
};

}  // namespace simqvfr::layer
