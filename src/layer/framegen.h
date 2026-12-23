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
//   came in clusters). Further (a stall) the state is the game's as before.
// - drain(): xrEndSession: a pending early wait joined, nothing kept. drop(): the kept frame forgotten.
// After kFailLimit generated frames in a row fail at the runtime's xrEndFrame the pacer gives up for the session
// (gave_up(); FramegenBlock::Failed).
//
// Split threads (FramegenThreads::Split: a game that waits on one thread and ends frames on another, ACE's sim and
// GameThread, on its D3D12 composition: composedD3D12). The runtime must see wait, begin, end in order, and the game's
// xrEndFrame for frame N may come after its xrWaitFrame for N+1 began on the other thread, so the slot between is made
// on the ending thread, right after the game's xrEndFrame for frame N went to the runtime: split_slot() runs the
// runtime's xrWaitFrame for it, its xrBeginFrame, the warp and its xrEndFrame. The game's next xrWaitFrame (on its own
// thread) is held by the layer until that slot is submitted (owed(): a frame handed out while armed, its slot not yet
// made), then split_wait() gives it the runtime's next wait. When split_slot's wait didn't end in a generated frame
// (shouldRender false, a missed slot, xrBeginFrame failed) its state is the game's: handed to the game's next
// xrWaitFrame (handoff), held to its wake-up there for a missed slot as on one thread. The slot's wait starts early, on
// the layer's worker at the game's xrBeginFrame (split_began), joined on the ending thread; late-frame cover (cover =
// true) runs on split threads too, so a refresh-late frame's next slot is covered instead of starving the next frame to
// one period. Fixed 2x and Automatic 2x: Automatic's full rate disarms at the game's next xrWaitFrame (FramegenBlock::AutomaticIdle, the
// same live disarm as framegen_sweep's SweepOff), a slot already owed made or its early wait's state handed on, and its
// need is measured per thread (framegen_cpu_need). The runtime still sees wait, begin, end in order: the game's wait
// comes only after the slot's end, and the slot's wait only after the game's xrBeginFrame of the frame before it. (The same design and names as the plain-eyes split threads of feature/framegen-plain-eyes, 6ae77eed.)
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
    VectorXr,         // VectorXR's frame generation: its layer loaded, or xrEndFrame outnumbering xrBeginFrame
    Chained,          // the game chains structures into xrWaitFrame
    OtherThread,      // the game waits on another thread than it ends frames on, not on a split-capable path
                      // (framegen_threads: ACE's D3D12 composition is)
    AutomaticIdle,    // Automatic 2x: the game holds the full rate, so no frame is generated (FramegenAutomatic)
    SweepOff,         // framegen_sweep's frame generation off step (a test): nothing generated, the game at its own rate
    MenuOff,          // turned off live (the headset menu's or the launcher's Off: [experiment] framegen=0 re-read):
                      // nothing generated, the game at its own rate; on again live the same way
    Failed,           // the generated frames failed at the runtime: off for the session
};

// The threads the game waits and ends frames on (thread ids; 0 not seen yet):
// - Same: one thread (LMU), or no frame ended yet: the pacer's wait() on the game's thread, as always.
// - Split: a split-capable path on two threads (`splitCapable`: ACE's D3D12 composition, composedD3D12): the slot
//   between on the ending thread (split_slot, split_wait).
// Not split-capable (the D3D11 composition keeps its copy on the waiting thread) two threads block (OtherThread).
// Automatic 2x runs on either (it blocked split threads until ace-framegen-auto: its need read one thread's numbers).
enum class FramegenThreads { Same, Split };

struct FramegenThreadChoice {
    FramegenThreads threads = FramegenThreads::Same;
    FramegenBlock block = FramegenBlock::None;
};

inline FramegenThreadChoice framegen_threads(uint32_t waitThread, uint32_t endThread, bool splitCapable) {
    if (!endThread || endThread == waitThread)
        return {FramegenThreads::Same, FramegenBlock::None};
    if (!splitCapable)
        return {FramegenThreads::Same, FramegenBlock::OtherThread};
    return {FramegenThreads::Split, FramegenBlock::None};
}

// Automatic 2x's CPU need for one real frame (ns), by the threads the game runs its frames on:
// - One thread (LMU): the frame's interval (xrEndFrame to xrEndFrame) less the time it was held in xrWaitFrame.
// - Split threads (ACE: its simulation waits on one thread, its render thread begins and ends the frame): the larger of
//   the two threads' own work. The waiting thread's: from its last xrWaitFrame's return to its next call (`waitWorkNs`,
//   the layer's holds and the runtime's wait left out). The ending thread's: from its xrBeginFrame to its xrEndFrame
//   (`renderWorkNs`; 0 not known: the frame begun on another thread). The one-thread rule there would count the
//   other thread's work and the slot between made on the ending thread (the runtime's wait for the slot, ~5 ms a frame
//   in ace-framegen6c) as the game's.
inline int64_t framegen_cpu_need(bool split, int64_t intervalNs, int64_t waitHoldNs, int64_t waitWorkNs,
                                 int64_t renderWorkNs) {
    if (!split)
        return std::max<int64_t>(0, intervalNs - waitHoldNs);
    return std::max<int64_t>({0, waitWorkNs, renderWorkNs});
}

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
    bool vectorXr = false;
    bool chained = false;
    uint32_t waitThread = 0, endThread = 0;  // the game's waiting thread and ending thread (framegen_threads)
    bool automatic = false;                  // Automatic 2x asked for (one thread or split)
    bool automaticIdle = false;  // Automatic 2x's decision (framegen/framegen.cpp framegen_automatic_idle)
    bool sweepOff = false;       // framegen_sweep's step with frame generation off (a test)
    bool menuOff = false;        // turned off live ([experiment] framegen=0 re-read while it runs)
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
    if (g.vectorXr)
        return FramegenBlock::VectorXr;
    if (g.chained)
        return FramegenBlock::Chained;
    if (const FramegenThreadChoice t = framegen_threads(g.waitThread, g.endThread, g.composedD3D12);
        t.block != FramegenBlock::None)
        return t.block;
    if (g.sweepOff)
        return FramegenBlock::SweepOff;
    if (g.menuOff)
        return FramegenBlock::MenuOff;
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
    case FramegenBlock::VectorXr: return "framegen: off (VectorXR frame generation)";
    case FramegenBlock::Chained: return "framegen: off (the game chains structures into xrWaitFrame)";
    case FramegenBlock::OtherThread:
        return "framegen: off (the game waits for frames on another thread than it ends them; only ACE's D3D12 composition "
               "makes the slot between on the ending thread)";
    case FramegenBlock::AutomaticIdle: return "framegen: Automatic at the full rate (the game holds the refresh; nothing generated)";
    case FramegenBlock::SweepOff:
        return "framegen: off for the sweep's step (framegen_sweep: real frames only, the game at its own rate; nothing "
               "generated)";
    case FramegenBlock::MenuOff:
        return "framegen: off live (the menu's Off: [experiment] framegen=0; nothing generated, the game at its own rate; "
               "on again live with Fixed or Automatic)";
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
// - At 2x, the full rate when the full rate's predicted delivered share, the refresh / the game's need (read as a need,
//   so a threshold over 100% still means something) with the need the larger of CPU and GPU at the 90th percentile of
//   the last kAutoTwoXWindow frames, reaches the return threshold: belowShare x (1 + headroomShare), the headroom a margin over the kick-in so the full rate it
//   returns to sits above it (a player who set "2x below 55%" runs a game at 80% at the full rate). Put as a need: under
//   a refresh / (belowShare x (1 + headroomShare)), 9.66 ms of 11.1 at 92% / 25% (90 Hz), 12.1 of 13.9 at 72 Hz. Before
//   2.0.1 a threshold of 100% or more was capped at "the refresh held with the headroom spare" (the need under
//   (1 - headroomShare) of a refresh: 8.33 ms at 90 Hz) while the kick-in only fires over a refresh / belowShare (12.1
//   ms): a game needing 8.4 to 12 ms held 90 Hz at the full rate but, once at 2x, never returned (a user's report: fine at
//   72 Hz, stuck at 2x at 90 until the kick-in was lowered and raised again). At least kAutoHoldNs since the last switch
//   and the backoff since the last fall back. The return sits over the kick-in by the margin, so the two rules don't flap
//   on each other; the backoff catches a prediction that was wrong.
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
        double intervalP50Ms = 0;  // the game's xrEndFrame to xrEndFrame at the median, the last frames before it
        double predictedShare = -1;  // the full rate's predicted delivered share at the switch (-1: not known yet)
    };
    double belowShare = 0.95;    // the player's kick-in: 2x below this share of the refresh (0.5-0.98)
    double headroomShare = 0.25; // the player's headroom: the return threshold's margin over the kick-in (0.1-0.5)
    int64_t cycleNs = 0;

    Mode mode() const { return mode_; }
    // The return threshold: belowShare x (1 + headroomShare), as a share of the refresh the full rate is predicted to
    // deliver (over 1.0: the refresh held with that much to spare).
    double return_share() const { return belowShare * (1.0 + headroomShare); }
    // The full rate again from 2x: the need (the larger of CPU and GPU at the 90th percentile) under a refresh / the
    // return threshold.
    int64_t return_need_ns(int64_t periodNs) const {
        return static_cast<int64_t>(static_cast<double>(periodNs) / return_share());
    }
    bool return_ok(int64_t needNs, int64_t periodNs) const { return periodNs > 0 && needNs < return_need_ns(periodNs); }
    static double predicted_share(int64_t needNs, int64_t periodNs) {
        return needNs > 0 ? std::min(1.0, static_cast<double>(periodNs) / static_cast<double>(needNs)) : 1.0;
    }
    // The last predicted share read at 2x (its window full), -1 before one or at the full rate.
    double last_predicted_share() const { return mode_ == Mode::TwoX ? predicted_ : -1.0; }
    // The last need p90 read at 2x (its window full; the larger of CPU and GPU), -1 before one or at the full rate.
    double last_need_p90_ms() const { return mode_ == Mode::TwoX ? needP90Ms_ : -1.0; }
    // The settings changed (the menu, the sweep): the backoff starts over, so the new setting is tried after the hold.
    void settings_changed() { backoffNs_ = 0; }
    double interval_p50_ms() const { return static_cast<double>(interval_p50()) / 1e6; }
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
        recent_[recentCount_ % kAutoFullWindow] = intervalNs;
        ++recentCount_;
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
        predicted_ = predicted_share(std::max(cpu, gpu), periodNs);
        needP90Ms_ = s.needP90Ms;
        s.predictedShare = predicted_;
        if (return_ok(std::max(cpu, gpu), periodNs) && nowNs - sinceNs_ >= kAutoHoldNs && nowNs - sinceNs_ >= backoffNs_)
            switch_to(Mode::Full, nowNs, "the game's need under a refresh / (kick-in x (1 + headroom))", s);
        return s;
    }

private:
    void switch_to(Mode to, int64_t nowNs, const char* why, Switch& s) {
        s.intervalP50Ms = static_cast<double>(interval_p50()) / 1e6;
        mode_ = to;
        if (to == Mode::TwoX)
            predicted_ = needP90Ms_ = -1;  // read again once the 2x window fills
        sinceNs_ = nowNs;
        needCount_ = intervalCount_ = 0;
        ++time_.switches;
        s.happened = true;
        s.to = to;
        s.why = why;
    }
    // The median of the last kAutoFullWindow intervals counted (either mode), 0 with none.
    int64_t interval_p50() const {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(recentCount_, kAutoFullWindow));
        if (!n)
            return 0;
        std::array<int64_t, kAutoFullWindow> v = recent_;
        std::nth_element(v.begin(), v.begin() + n / 2, v.begin() + n);
        return v[n / 2];
    }
    Mode mode_ = Mode::TwoX;
    double predicted_ = -1, needP90Ms_ = -1;
    int64_t lastNs_ = 0, sinceNs_ = 0, backoffNs_ = 0;
    std::array<int64_t, kAutoFullWindow> recent_{};
    uint64_t recentCount_ = 0;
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
        int64_t firstWaitMaxNs = 0;  // the slot between's wait, the longest
        // Split threads: slots run on the ending thread (generated, failed or handed to the game), and of those the
        // runtime's state handed to the game's next wait; frames ended with a slot owed but none made (not kept, or
        // disarmed); kept frames ended with no slot owed (out of order: the game's wait let go, or a frame waited
        // before arming); the ending thread's whole time in a slot (the runtime's wait, begin, warp, end).
        uint64_t splitSlots = 0, splitHandoffs = 0, splitNoSlot = 0, splitUnowed = 0;
        int64_t splitSlotNs = 0, splitSlotMaxNs = 0;
        // The game's xrWaitFrame held for the slot (split threads): how often, how long; let go with no xrEndFrame.
        uint64_t splitHeld = 0, splitLetGo = 0;
        int64_t splitHeldNs = 0, splitHeldMaxNs = 0;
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
        endedTime_ = displayTime;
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
        owed_ = handoff_ = false;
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
        owed_ = handoff_ = false;
        owedTime_ = endedTime_ = 0;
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
    // Split threads, on the ending thread right after real_ended(): the slot between owed for the frame just ended
    // (the runtime's wait, begin, the warp, end), or its state kept for the game's next wait (handoff). False: no slot
    // was owed, or none made (nothing kept, disarmed, given up: the game's next wait is its own).
    bool split_slot(bool armed, const Runtime& rt, Waited& out) {
        out = {};
        // The slot owed is this frame's (its display time the one handed out): another's (an xrEndFrame after the hold
        // let go, the next frame already handed out) stays owed, its early wait left pending.
        if (owed_ && endedTime_ != owedTime_) {
            if (kept_)
                ++stats_.splitUnowed;
            kept_ = false;
            return false;
        }
        const bool make = owed_ && armed && kept_ && !failedOut_;
        if (!owed_ && kept_)
            ++stats_.splitUnowed;  // a kept frame with no slot owed: its wait didn't come through split_wait
        else if (owed_ && !make)
            ++stats_.splitNoSlot;
        owed_ = kept_ = false;
        if (!make && !pending_)
            return false;
        // The slot's wait: the early one (started at the game's xrBeginFrame, split_began) joined, or inline.
        const int64_t t0 = clock_();
        XrFrameState first{XR_TYPE_FRAME_STATE};
        XrResult r = XR_SUCCESS;
        int64_t startNs = t0, returned = 0;
        if (pending_) {
            pending_ = false;
            out.early = true;
            startNs = earlyStartNs_;
            r = rt.joinWait(first, returned);
        } else {
            r = rt.wait(first);
            returned = clock_();
        }
        out.firstWaitNs = clock_() - t0;
        if (!make) {  // an early wait and no slot to make: its state the game's next wait's
            if (XR_SUCCEEDED(r)) {
                out.kind = Kind::Joined;
                ++stats_.joined;
                copy_state(first, handoffState_);
                handoff_ = true;
                handoffWaited_ = out;
                ++stats_.splitHandoffs;
            } else {
                out.kind = Kind::PassThrough;
                out.generatedResult = r;
                ++stats_.passThrough;
            }
            return true;
        }
        ++stats_.splitSlots;
        if (out.early)
            ++stats_.early;
        if (XR_FAILED(r)) {  // no frame waited: the game's next wait is its own
            out.kind = Kind::PassThrough;
            out.generatedResult = r;
            ++stats_.passThrough;
        } else {
            fill(rt, first, startNs, returned, handoffState_, out, true);
            if (out.kind != Kind::Generated) {
                handoff_ = true;
                handoffWaited_ = out;
                ++stats_.splitHandoffs;
            }
        }
        add(clock_() - t0, stats_.splitSlotNs, stats_.splitSlotMaxNs);
        return true;
    }
    // Split threads, the game's xrWaitFrame once its hold is over (owed() false): the state handed over by split_slot
    // (a missed slot's held to its wake-up), or the runtime's wait as it is. A frame handed out armed and to be
    // rendered owes its slot between.
    XrResult split_wait(bool armed, const Runtime& rt, XrFrameState& state, Waited& out) {
        out = {};
        if (pending_) {  // an early wait whose slot was let go (no xrEndFrame in time): its state the game's
            pending_ = false;
            const int64_t t0 = clock_();
            XrFrameState first{XR_TYPE_FRAME_STATE};
            int64_t returned = 0;
            const XrResult r = rt.joinWait(first, returned);
            out.early = true;
            out.firstWaitNs = clock_() - t0;
            handoff_ = false;
            if (XR_FAILED(r)) {
                out.kind = Kind::PassThrough;
                ++stats_.passThrough;
                owed_ = false;
                return r;
            }
            out.kind = Kind::Joined;
            ++stats_.joined;
            copy_state(first, state);
            gameWaitNs_ = clock_();
            owed_ = armed && state.shouldRender;
            owedTime_ = state.predictedDisplayTime;
            return r;
        }
        if (handoff_) {
            handoff_ = false;
            out = handoffWaited_;
            copy_state(handoffState_, state);
            if (out.kind == Kind::Missed && out.wakeKnown) {
                const int64_t wake = handoffState_.predictedDisplayTime - lead();
                const int64_t now = clock_();
                const XrDuration period = handoffState_.predictedDisplayPeriod;
                if (rt.sleepUntil && wake > now + kThrottleMinNs && wake - now < 2 * period) {
                    rt.sleepUntil(wake);
                    out.throttledNs = clock_() - now;
                    ++stats_.throttled;
                    add(out.throttledNs, stats_.throttledNs, stats_.throttledMaxNs);
                }
            }
            gameWaitNs_ = clock_();
            owed_ = armed && state.shouldRender;
            owedTime_ = state.predictedDisplayTime;
            return XR_SUCCESS;
        }
        out.kind = Kind::Real;
        const int64_t t0 = clock_();
        const XrResult r = rt.wait(state);
        if (XR_SUCCEEDED(r))
            game_waited(state, clock_() - t0 > kThrottleMinNs);  // a wait that held: it returned at the wake-up
        owed_ = XR_SUCCEEDED(r) && armed && state.shouldRender;
        owedTime_ = state.predictedDisplayTime;
        return r;
    }
    // Split threads, the game's xrBeginFrame succeeded for a frame that owes its slot: the runtime's wait for that slot
    // starts on the layer's worker (as began() on one thread), joined by split_slot on the ending thread.
    void split_began(const Runtime& rt) {
        if (!owed_ || pending_ || failedOut_ || !rt.startWait || !rt.joinWait)
            return;
        earlyStartNs_ = clock_();
        rt.startWait();
        pending_ = true;
    }
    // Split threads: the game's xrWaitFrame was held `heldNs` for the slot; `letGo`: its xrEndFrame never came within
    // the hold's limit, the slot forgotten (the game waits on its own; that frame's end then makes none).
    void split_held(int64_t heldNs, bool letGo) {
        ++stats_.splitHeld;
        add(heldNs, stats_.splitHeldNs, stats_.splitHeldMaxNs);
        if (letGo) {
            ++stats_.splitLetGo;
            owed_ = false;
        }
    }
    bool owed() const { return owed_; }
    bool handoff() const { return handoff_; }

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
    // `split` (split threads, on the ending thread): no hold to a missed slot's wake-up (the game's wait does it), no
    // wait for the game's slot (the game's own, split_wait); a state not generated is left in `state` for the game.
    XrResult fill(const Runtime& rt, const XrFrameState& first, int64_t startNs, int64_t returnedNs, XrFrameState& state,
                  Waited& out, bool split = false) {
        const XrDuration period = first.predictedDisplayPeriod;
        if (!first.shouldRender) {
            ++stats_.passThrough;
            out.kind = Kind::PassThrough;
            copy_state(first, state);
            return XR_SUCCESS;
        }
        // The slot right after the kept frame's (within half a period); later, the game was too slow for it. A refresh
        // late (up to kCoverPeriods) with cover on: that slot generated from the kept frame too (single-thread and split
        // threads alike, breaking miss clusters).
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
                if (!split && rt.sleepUntil && wake > now + kThrottleMinNs && wake - now < 2 * period) {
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
        if (split) {
            out.kind = Kind::Generated;
            stats_.firstWaitNs += out.firstWaitNs;
            stats_.firstWaitMaxNs = std::max(stats_.firstWaitMaxNs, out.firstWaitNs);
            add(out.lateNs, stats_.lateNs, stats_.lateMaxNs);
            add(out.beginNs, stats_.beginNs, stats_.beginMaxNs);
            add(out.endNs, stats_.endNs, stats_.endMaxNs);
            return XR_SUCCESS;
        }
        const XrResult second = rt.wait(state);
        out.secondWaitNs = clock_() - t3;
        if (XR_SUCCEEDED(second))
            game_waited(state, out.secondWaitNs > kThrottleMinNs);  // a wait that held: it returned at the wake-up
        out.kind = Kind::Generated;
        stats_.firstWaitNs += out.firstWaitNs;
        stats_.firstWaitMaxNs = std::max(stats_.firstWaitMaxNs, out.firstWaitNs);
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
    // Split threads: a frame handed to the game armed whose slot between isn't made yet; the runtime's state from the
    // slot's wait kept for the game's next wait (and that slot's record).
    bool owed_ = false;
    XrTime owedTime_ = 0, endedTime_ = 0;  // the owing frame's display time; the last xrEndFrame's
    bool handoff_ = false;
    XrFrameState handoffState_{XR_TYPE_FRAME_STATE};
    Waited handoffWaited_;
};

}  // namespace simqvfr::layer
