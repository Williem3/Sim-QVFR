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
//   On a missed slot the runtime may hand back the later slot's state before that slot's own wake-up (Pimax: the
//   early wait came back at once with a slot two on). The game is then held until that wake-up (sleepUntil), as the
//   runtime's own wait would have held it, so its frame starts in its own slot rather than early. The wake-up is the
//   display time less the runtime's usual lead (the median of display time minus return time over its recent waits
//   that held: the two clocks' offset is in it too).
//   Late-frame cover (cover = true): when real frame N came a refresh late, the runtime's next slot is two periods past
//   N's display time; that slot (up to kCoverPeriods past it) is generated from N too (Waited::cover) and the game gets
//   the slot after, so the game keeps two periods a frame instead of being handed one period for its next (the misses
//   came in clusters, framegen13). Further (a stall) the state is the game's as before.
// - drain(): xrEndSession: a pending early wait joined, nothing kept. drop(): the kept frame forgotten.
// After kFailLimit generated frames in a row fail at the runtime's xrEndFrame the pacer gives up for the session
// (gave_up(); FramegenBlock::Failed).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>

#include "xr.h"

namespace simqvfr::layer {

// Why frame generation isn't armed this frame (None: armed).
enum class FramegenBlock {
    None,
    Off,              // [experiment] framegen=0
    BaselineRun,      // a baseline or log-only run: the game's frame pacing left as it is
    NoVectors,        // the game's mod delivers no motion vectors (adapter.h framegen_caps)
    NotComposited,    // not QVFR on the layer-composited path (views4, D3D11 composition, separate views; or ACE's D3D12
                      // replay compose with the D3D11On12 backend: composedD3D12)
    NativeQuad,       // native quad views: the runtime composes the four views itself
    Turbo,            // [cpu] turbo: its own wait on a worker and this pacing can't share the frame loop
    FrameGeneration,  // Cheeky's frame generation (fg=1)
    VectorXr,         // VectorXR's frame generation: its layer loaded, or xrEndFrame outnumbering xrBeginFrame
    Chained,          // the game chains structures into xrWaitFrame
    OtherThread,      // the game waits on another thread than it ends frames on (the copy needs its D3D11 context)
    AutomaticIdle,    // Automatic 2x: the game holds the full rate, so no frame is generated (FramegenAutomatic)
    Failed,           // the generated frames failed at the runtime: off for the session
};

struct FramegenGuards {
    bool wanted = false;
    bool cpuSettings = false;
    bool vectors = false;  // the game's mod delivers motion vectors (adapter.h FramegenCaps::vectors)
    bool composited = false;
    // ACE's D3D12 composition (replay compose on a D3D12 session) with the D3D11On12 backend ready
    // (layer/framegen_d3d12.h): composed by the layer too, on the other API.
    bool composedD3D12 = false;
    bool nativeQuad = false;
    bool turbo = false;
    bool frameGeneration = false;
    bool vectorXr = false;
    bool chained = false;
    bool otherThread = false;
    bool automaticIdle = false;  // Automatic 2x's decision (framegen.cpp framegen_automatic_idle)
    bool failed = false;
};

inline FramegenBlock framegen_block(const FramegenGuards& g) {
    if (!g.wanted)
        return FramegenBlock::Off;
    if (!g.cpuSettings)
        return FramegenBlock::BaselineRun;
    if (!g.vectors)
        return FramegenBlock::NoVectors;
    if (!g.composited && !g.composedD3D12)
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
    if (g.automaticIdle)
        return FramegenBlock::AutomaticIdle;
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
    case FramegenBlock::NoVectors: return "framegen: off (this game's mod delivers no motion vectors yet)";
    case FramegenBlock::NotComposited: return "framegen: off (not QVFR composed by the layer)";
    case FramegenBlock::NativeQuad: return "framegen: off (native quad views: the runtime composes the views)";
    case FramegenBlock::Turbo: return "framegen: off (turbo mode is on)";
    case FramegenBlock::FrameGeneration: return "framegen: off (Cheeky's frame generation is on)";
    case FramegenBlock::VectorXr: return "framegen: off (VectorXR frame generation)";
    case FramegenBlock::Chained: return "framegen: off (the game chains structures into xrWaitFrame)";
    case FramegenBlock::OtherThread: return "framegen: off (the game waits for frames on another thread than it ends them)";
    case FramegenBlock::AutomaticIdle: return "framegen: Automatic at the full rate (the game holds the refresh; nothing generated)";
    case FramegenBlock::Failed: return "framegen: off for this session (the generated frames failed at the runtime)";
    }
    return "framegen: off";
}

// Automatic 2x ([experiment] framegen_automatic=1): the game at the full refresh with nothing generated while it holds
// it, 2x only while it can't, back to the full rate when it could again. Fed once a real frame (the game's xrEndFrame)
// with the refresh period, the frame's interval (xrEndFrame to xrEndFrame), its CPU need (that interval less the time it
// was held in xrWaitFrame: measurable at 2x too, where the pacing holds it) and its GPU need (the GPU's busy share of that
// interval, less what frame generation itself took).
// - At the full rate, 2x when the delivered rate falls under `belowShare` of the refresh (the player's "use 2x below N
//   fps"): over the last kAutoFullWindow frames (~1 s), or by kAutoBurstMargin more over the last kAutoBurstWindow (a
//   burst of missed refreshes; it scales with the setting, so a player who set it low rides out dips). No hold: a
//   missed refresh is visible.
// - At 2x, the full rate when the game's need (the larger of CPU and GPU) at the 90th percentile of the last
//   kAutoTwoXWindow frames is under (1 - headroomShare) of a refresh (the player's headroom), at least kAutoHoldNs since
//   the last switch and the backoff since the last fall back. The full rate would then hold the refresh, above any
//   belowShare (kept under 100%): the two rules can't flap on each other by design.
// - Backoff: a full-rate stretch shorter than kAutoShortFullNs that fell back doubles the wait before the next try
//   (kAutoBackoffNs to kAutoBackoffMaxNs); a long one resets it.
// - Loading and menus: an interval past kAutoStallPeriods periods isn't counted, and nothing switches on it.
// - cycleNs (a test, [experiment] framegen_auto_cycle_s): the states in turn every cycleNs, whatever the numbers.
// The modes are an enum: adaptive fill (the game free, every frame warped to its display moment) slots in between.
class FramegenAutomatic {
public:
    enum class Mode { TwoX, Full };
    static constexpr int kAutoFullWindow = 72, kAutoTwoXWindow = 108, kAutoBurstWindow = 10;
    static constexpr double kAutoBurstMargin = 0.10, kAutoStallPeriods = 4.0;
    static constexpr int64_t kAutoHoldNs = 5'000'000'000, kAutoShortFullNs = 30'000'000'000;
    static constexpr int64_t kAutoBackoffNs = 10'000'000'000, kAutoBackoffMaxNs = 60'000'000'000;
    struct Switch {
        bool happened = false;
        Mode to = Mode::TwoX;
        const char* why = "";
        double needP90Ms = 0, cpuP90Ms = 0, gpuP90Ms = 0, periodMs = 0, deliveredShare = 0;  // what it went on
    };
    double belowShare = 0.95;    // the player's kick-in: 2x below this share of the refresh (0.5-0.98)
    double headroomShare = 0.25; // the player's headroom: the full rate again with the need under 1 - this (0.1-0.5)
    int64_t cycleNs = 0;

    Mode mode() const { return mode_; }
    struct Time {
        double twoXSeconds = 0, fullSeconds = 0;
        int switches = 0;
    };
    Time take_time() {
        const Time t = time_;
        time_ = {};
        return t;
    }

    Switch frame(int64_t nowNs, int64_t periodNs, int64_t intervalNs, int64_t cpuNs, int64_t gpuNs) {
        Switch s;
        if (lastNs_ > 0 && nowNs > lastNs_)
            (mode_ == Mode::TwoX ? time_.twoXSeconds : time_.fullSeconds) += static_cast<double>(nowNs - lastNs_) / 1e9;
        lastNs_ = nowNs;
        if (sinceNs_ == 0)
            sinceNs_ = nowNs;
        if (periodNs <= 0)
            return s;
        s.periodMs = static_cast<double>(periodNs) / 1e6;
        if (cycleNs > 0) {
            if (nowNs - sinceNs_ >= cycleNs)
                switch_to(mode_ == Mode::TwoX ? Mode::Full : Mode::TwoX, nowNs, "the test cycle", s);
            return s;
        }
        if (intervalNs > static_cast<int64_t>(kAutoStallPeriods * static_cast<double>(periodNs)))
            return s;
        if (mode_ == Mode::Full) {
            intervals_[intervalCount_ % kAutoFullWindow] = intervalNs;
            ++intervalCount_;
            const auto delivered = [&](int frames) {  // the refreshes' share delivered over the last `frames` frames
                int64_t sum = 0;
                for (int i = 0; i < frames; ++i)
                    sum += intervals_[(intervalCount_ - 1 - i) % kAutoFullWindow];
                return sum > 0 ? static_cast<double>(frames) * static_cast<double>(periodNs) / static_cast<double>(sum) : 1.0;
            };
            const double burst = intervalCount_ >= static_cast<uint64_t>(kAutoBurstWindow) ? delivered(kAutoBurstWindow) : 1.0;
            const double longer = intervalCount_ >= static_cast<uint64_t>(kAutoFullWindow) ? delivered(kAutoFullWindow) : 1.0;
            const bool burstLow = burst < belowShare - kAutoBurstMargin;
            if (burstLow || longer < belowShare) {
                s.deliveredShare = burstLow ? burst : longer;
                backoffNs_ = nowNs - sinceNs_ < kAutoShortFullNs
                                 ? std::min(backoffNs_ > 0 ? backoffNs_ * 2 : kAutoBackoffNs, kAutoBackoffMaxNs)
                                 : kAutoBackoffNs;
                switch_to(Mode::TwoX, nowNs, burstLow ? "a burst of missed refreshes" : "the delivered rate under the setting", s);
            }
            return s;
        }
        cpu_[needCount_ % kAutoTwoXWindow] = cpuNs;
        gpu_[needCount_ % kAutoTwoXWindow] = gpuNs;
        ++needCount_;
        if (needCount_ < static_cast<uint64_t>(kAutoTwoXWindow))
            return s;
        const auto p90 = [](std::array<int64_t, kAutoTwoXWindow> v) {
            std::nth_element(v.begin(), v.begin() + kAutoTwoXWindow * 9 / 10, v.end());
            return v[kAutoTwoXWindow * 9 / 10];
        };
        const int64_t cpu = p90(cpu_), gpu = p90(gpu_);
        s.cpuP90Ms = static_cast<double>(cpu) / 1e6;
        s.gpuP90Ms = static_cast<double>(gpu) / 1e6;
        s.needP90Ms = std::max(s.cpuP90Ms, s.gpuP90Ms);
        if (std::max(cpu, gpu) < static_cast<int64_t>((1.0 - headroomShare) * static_cast<double>(periodNs)) &&
            nowNs - sinceNs_ >= kAutoHoldNs && nowNs - sinceNs_ >= backoffNs_)
            switch_to(Mode::Full, nowNs, "the game's need fits a refresh with the headroom", s);
        return s;
    }

private:
    void switch_to(Mode to, int64_t nowNs, const char* why, Switch& s) {
        mode_ = to;
        sinceNs_ = nowNs;
        needCount_ = intervalCount_ = 0;
        ++time_.switches;
        s.happened = true;
        s.to = to;
        s.why = why;
    }
    Mode mode_ = Mode::TwoX;
    int64_t lastNs_ = 0, sinceNs_ = 0, backoffNs_ = 0;
    std::array<int64_t, kAutoTwoXWindow> cpu_{}, gpu_{};
    uint64_t needCount_ = 0;
    std::array<int64_t, kAutoFullWindow> intervals_{};
    uint64_t intervalCount_ = 0;
    Time time_;
};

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
        // Holds the game's thread until the clock reads `untilNs` (unset: a missed slot isn't throttled).
        std::function<void(int64_t untilNs)> sleepUntil;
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
        // Missed: the slot's display time past the kept frame's, in periods; when the wait for it started after the
        // game's last wait returned (early wait) and how long it held; how far before the slot's estimated wake-up it
        // returned (negative: after it; 0 with no estimate yet); how long the game was then held to that wake-up.
        double periodsAhead = 0;
        int64_t startAfterGameNs = 0, blockedNs = 0, returnedBeforeWakeNs = 0, throttledNs = 0;
        bool wakeKnown = false;
        bool cover = false;  // Generated: a late-frame cover (the slot past the one right after the kept frame's)
    };
    struct Stats {
        uint64_t real = 0, generated = 0, missed = 0, passThrough = 0, failed = 0, unkept = 0, early = 0, joined = 0;
        uint64_t covered = 0;  // of the generated, late-frame covers
        uint64_t intervals = 0;
        int64_t intervalNs = 0, intervalMaxNs = 0;  // the game's xrEndFrame to xrEndFrame
        // Over the slots between submitted (generated or failed): summed, and the longest.
        int64_t firstWaitNs = 0, secondWaitNs = 0;
        int64_t lateNs = 0, lateMaxNs = 0, beginNs = 0, beginMaxNs = 0, endNs = 0, endMaxNs = 0;
        uint64_t throttled = 0;  // missed slots whose state came before its wake-up: the game held to it
        int64_t throttledNs = 0, throttledMaxNs = 0;
    };
    static constexpr int64_t kThrottleMinNs = 200'000;  // closer to the wake-up than this: not held
    static constexpr double kCoverPeriods = 2.5;         // a late-frame cover up to this far past the kept frame's
    bool cover = false;                                  // late-frame cover on (the layer's framegen_cover)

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
        earlyStartNs_ = clock_();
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
            return fill(rt, first, earlyStartNs_, returned, state, out);
        }
        if (!armed || !kept_ || failedOut_) {
            kept_ = false;
            out.kind = Kind::Real;
            const XrResult r = rt.wait(state);
            if (XR_SUCCEEDED(r))
                game_waited(state, true);
            return r;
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
        return fill(rt, first, t0, returned, state, out);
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
        leads_ = {};
        leadCount_ = 0;
        gameWaitNs_ = earlyStartNs_ = 0;
    }
    // The runtime's usual lead (display time less the clock at its wait's return), 0 with fewer than 8 samples.
    int64_t lead() const {
        if (leadCount_ < 8)
            return 0;
        const size_t n = std::min<size_t>(leadCount_, leads_.size());
        std::array<int64_t, kLeads> v = leads_;
        std::nth_element(v.begin(), v.begin() + n / 2, v.begin() + n);
        return v[n / 2];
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

    // The game got `s` from a runtime wait; `held`: that wait held until the slot's wake-up (the lead sampled).
    void game_waited(const XrFrameState& s, bool held) {
        gameWaitNs_ = clock_();
        if (held && s.predictedDisplayTime > 0) {
            leads_[leadCount_ % kLeads] = s.predictedDisplayTime - gameWaitNs_;
            ++leadCount_;
        }
    }

    // The slot between (the runtime's state `first`, returned at `returnedNs`) filled with the kept frame, then the
    // game's own wait; or `first` given to the game.
    XrResult fill(const Runtime& rt, const XrFrameState& first, int64_t startNs, int64_t returnedNs, XrFrameState& state,
                  Waited& out) {
        const XrDuration period = first.predictedDisplayPeriod;
        if (!first.shouldRender) {
            ++stats_.passThrough;
            out.kind = Kind::PassThrough;
            copy_state(first, state);
            return XR_SUCCESS;
        }
        // The slot right after the kept frame's (within half a period); later, the game was too slow for it. A refresh
        // late (up to kCoverPeriods) with cover on: that slot generated from the kept frame too.
        const double ahead = period > 0 ? static_cast<double>(first.predictedDisplayTime - lastRealTime_) /
                                              static_cast<double>(period)
                                        : 0.0;
        if (period > 0 && ahead > 1.5 && cover && ahead <= kCoverPeriods) {
            out.cover = true;
            out.periodsAhead = ahead;
            ++stats_.covered;
        } else if (period > 0 && first.predictedDisplayTime - lastRealTime_ > period + period / 2) {
            ++stats_.missed;
            out.kind = Kind::Missed;
            out.periodsAhead = static_cast<double>(first.predictedDisplayTime - lastRealTime_) / static_cast<double>(period);
            out.startAfterGameNs = out.early && gameWaitNs_ ? startNs - gameWaitNs_ : 0;
            out.blockedNs = returnedNs - startNs;
            copy_state(first, state);
            // Held to the slot's own wake-up when the state came before it (not past two periods: a bad estimate).
            if (const int64_t lead = this->lead(); lead) {
                const int64_t wake = first.predictedDisplayTime - lead;
                out.wakeKnown = true;
                out.returnedBeforeWakeNs = wake - returnedNs;
                const int64_t now = clock_();
                if (rt.sleepUntil && wake > now + kThrottleMinNs && wake - now < 2 * period) {
                    rt.sleepUntil(wake);
                    out.throttledNs = clock_() - now;
                    ++stats_.throttled;
                    add(out.throttledNs, stats_.throttledNs, stats_.throttledMaxNs);
                }
            }
            gameWaitNs_ = clock_();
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
        if (XR_SUCCEEDED(second))
            game_waited(state, out.secondWaitNs > kThrottleMinNs);  // a wait that held: it returned at the wake-up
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
    static constexpr size_t kLeads = 31;
    std::array<int64_t, kLeads> leads_{};
    uint64_t leadCount_ = 0;
    int64_t gameWaitNs_ = 0;    // when the game last got a state
    int64_t earlyStartNs_ = 0;  // when the pending early wait started
};

}  // namespace simqvfr::layer
