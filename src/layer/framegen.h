// Frame generation 2x, phase 1 ([experiment] framegen=1): the game held at half the headset's refresh, the layer
// filling every other display slot itself. Phase 1 is pacing only: the "generated" frame is the last real frame's
// output again (copied into a swapchain of the layer's own), with the real frame's poses and FOVs, so the runtime's
// own reprojection turns it with the head. Phase 2 warps it.
//
// Inline on the game's thread, no worker: after the game's xrEndFrame for real frame N (submitted as always), the
// layer keeps what it submitted. At the game's next xrWaitFrame the layer runs the runtime's xrWaitFrame, xrBeginFrame
// and xrEndFrame for the slot between (frame N's image at that slot's display time), then the runtime's xrWaitFrame
// again, whose state the game gets: the game's xrBeginFrame and xrEndFrame are that second slot's. The runtime always
// sees wait, begin, end in order.
//
// FramegenPacer is that state machine, apart from the layer (tests/framegen_test.cpp runs it against a fake runtime):
// - real_ended(): the game's xrEndFrame went to the runtime; `kept`: the layer kept a copy of it to show again.
// - wait(): the game's xrWaitFrame. Armed with a kept frame: the slot between filled, then the game's own wait.
//   Otherwise the runtime's wait as it is (Kind::Real). Not generated (pass-through, the runtime's first state given
//   to the game): the runtime's shouldRender false, the game's frame took more than two display periods (its next
//   frame takes the first free slot: a missed slot), or the runtime's xrBeginFrame failed (the game's begin follows
//   the runtime's wait).
// - drop(): the kept frame forgotten (xrEndSession, a session's loss, framegen disarmed).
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
    Turbo,            // [cpu] turbo: its wait on a worker and this inline pacing can't share the frame loop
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
    };
    using Clock = std::function<int64_t()>;  // monotonic, nanoseconds
    static constexpr int kFailLimit = 3;

    enum class Kind {
        Real,         // the runtime's wait as it is (not armed, or nothing kept)
        Generated,    // the slot between filled; the game got the runtime's second wait
        Missed,       // the game took more than two periods: the runtime's first state given to the game
        PassThrough,  // shouldRender false or the runtime's begin failed: the runtime's first state given to the game
    };
    struct Waited {
        Kind kind = Kind::Real;
        XrResult generatedResult = XR_SUCCESS;  // Generated: the runtime's xrEndFrame for the slot between
        int64_t firstWaitNs = 0;   // the runtime's wait for the slot between (Generated, Missed, PassThrough)
        int64_t submitNs = 0;      // Generated: its xrBeginFrame, copy and xrEndFrame
        int64_t secondWaitNs = 0;  // Generated: the runtime's wait for the game's slot
        XrTime generatedTime = 0;  // Generated: the slot between's display time
    };
    struct Stats {
        uint64_t real = 0, generated = 0, missed = 0, passThrough = 0, failed = 0, unkept = 0;
        uint64_t intervals = 0;
        int64_t intervalNs = 0, intervalMaxNs = 0;  // the game's xrEndFrame to xrEndFrame
        int64_t firstWaitNs = 0, submitNs = 0, secondWaitNs = 0;  // summed over the generated frames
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

    XrResult wait(bool armed, const Runtime& rt, XrFrameState& state, Waited& out) {
        out = {};
        if (!armed || !kept_ || failedOut_) {
            kept_ = false;
            out.kind = Kind::Real;
            return rt.wait(state);
        }
        kept_ = false;  // one slot between per real frame
        const int64_t t0 = clock_();
        XrFrameState first{XR_TYPE_FRAME_STATE};
        const XrResult r = rt.wait(first);
        out.firstWaitNs = clock_() - t0;
        if (XR_FAILED(r)) {
            out.kind = Kind::PassThrough;
            ++stats_.passThrough;
            return r;
        }
        const XrDuration period = first.predictedDisplayPeriod;
        if (!first.shouldRender) {
            ++stats_.passThrough;
            out.kind = Kind::PassThrough;
            copy_state(first, state);
            return r;
        }
        // The slot right after the kept frame's (within half a period); later, the game was too slow for it.
        if (period > 0 && first.predictedDisplayTime - lastRealTime_ > period + period / 2) {
            ++stats_.missed;
            out.kind = Kind::Missed;
            copy_state(first, state);
            return r;
        }
        const int64_t t1 = clock_();
        const XrResult b = rt.begin();
        if (XR_FAILED(b)) {
            // The runtime saw a wait and no begin: the game's xrBeginFrame is that frame's.
            ++stats_.passThrough;
            out.kind = Kind::PassThrough;
            copy_state(first, state);
            return r;
        }
        out.generatedResult = rt.endGenerated(first.predictedDisplayTime);
        out.generatedTime = first.predictedDisplayTime;
        if (XR_FAILED(out.generatedResult)) {
            ++stats_.failed;
            if (++failsInRow_ >= kFailLimit)
                failedOut_ = true;
        } else {
            failsInRow_ = 0;
            ++stats_.generated;
        }
        const int64_t t2 = clock_();
        out.submitNs = t2 - t1;
        const XrResult second = rt.wait(state);
        out.secondWaitNs = clock_() - t2;
        out.kind = Kind::Generated;
        stats_.firstWaitNs += out.firstWaitNs;
        stats_.submitNs += out.submitNs;
        stats_.secondWaitNs += out.secondWaitNs;
        return second;
    }

    void drop() { kept_ = false; }
    // A new session: everything again, the failures too.
    void reset() {
        kept_ = failedOut_ = false;
        failsInRow_ = 0;
        lastEndNs_ = 0;
        lastRealTime_ = 0;
    }
    bool kept() const { return kept_; }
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

    Clock clock_;
    bool kept_ = false;
    bool failedOut_ = false;
    int failsInRow_ = 0;
    int64_t lastEndNs_ = 0;
    XrTime lastRealTime_ = 0;
    Stats stats_;
};

}  // namespace simqvfr::layer
