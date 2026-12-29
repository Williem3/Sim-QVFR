// The queue probe's arithmetic, without D3D12 or OpenXR, so --self-test can check it: when a game frame's GPU
// work waited, how much of that wait our own copy explains, whether the rest sat in a runtime call of ours, the
// summary of a segment, and the final verdict. All times are milliseconds on one CPU clock (probe_log.h).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace simqvfr::queue_probe {

// One game frame on the game queue: when ExecuteCommandLists was called, when its GPU work started and ended.
struct GameFrame {
    uint64_t number = 0;
    double submitMs = 0;
    double gpuStartMs = 0;
    double gpuEndMs = 0;
    bool timed = false;  // false: its timestamps never came back
};

// A CPU interval of a runtime call (xrReleaseSwapchainImage, xrEndFrame), or a GPU interval of our own copy.
struct Interval {
    double startMs = 0;
    double endMs = 0;
};

// What the waits of a segment's game frames add up to.
struct WaitSummary {
    size_t frames = 0;
    // wait: GPU start - max(submit, previous frame's GPU end). residual: the part of it our copy does not cover.
    double waitP50 = 0, waitP90 = 0, waitP99 = 0, waitMax = 0;
    double residualP50 = 0, residualP90 = 0, residualP99 = 0;
    double heldShare = 0;           // frames whose residual wait is over kWaitCountsMs, of all frames
    size_t waitsOver1Ms = 0;        // raw waits over kWaitCountsMs
    size_t explainedByCopy = 0;     // of those, the ones our copy covers (residual under kWaitCountsMs)
    size_t heldInCalls = 0;         // residual waits over kWaitCountsMs that overlap our release or xrEndFrame
    double gpuP50 = 0, gpuP90 = 0;  // GPU end - GPU start
    double framesPerSecond = 0;
};

// A wait shorter than this is the GPU's own scheduling, not a hold.
constexpr double kWaitCountsMs = 1.0;
// How much longer B's p90 residual wait may be than its paused baseline before the runtime is said to hold the queue.
constexpr double kHeldThresholdMs = 1.0;
// And in how many more of its frames.
constexpr double kHeldShare = 0.05;
// The verdict needs at least this many frames in each segment it compares.
constexpr size_t kMinFrames = 10;
// Shown frames of those the runtime asked for, and ended frames of those tried, for "accepted".
constexpr double kShownShare = 0.9;

inline double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const double position = fraction * static_cast<double>(values.size() - 1);
    const size_t low = static_cast<size_t>(position);
    const size_t high = std::min(low + 1, values.size() - 1);
    const double weight = position - static_cast<double>(low);
    return values[low] * (1 - weight) + values[high] * weight;
}

// When frame i's work could have started: a frame submitted while the previous one still ran is queued behind its
// own work, not held. withoutPrevious (the self-test's control) drops that rule.
inline double frame_ready_ms(const std::vector<GameFrame>& frames, size_t i, bool withoutPrevious = false) {
    double ready = frames[i].submitMs;
    if (!withoutPrevious && i > 0 && frames[i - 1].timed) ready = std::max(ready, frames[i - 1].gpuEndMs);
    return ready;
}

inline double frame_wait_ms(const std::vector<GameFrame>& frames, size_t i, bool withoutPrevious = false) {
    return std::max(0.0, frames[i].gpuStartMs - frame_ready_ms(frames, i, withoutPrevious));
}

inline bool overlaps(double startMs, double endMs, const std::vector<Interval>& intervals) {
    for (const Interval& interval : intervals)
        if (interval.startMs < endMs && interval.endMs > startMs) return true;
    return false;
}

// The part of [from, to] that none of the intervals covers.
inline double uncovered_ms(double from, double to, std::vector<Interval> intervals) {
    if (to <= from) return 0;
    std::sort(intervals.begin(), intervals.end(),
              [](const Interval& a, const Interval& b) { return a.startMs < b.startMs; });
    double covered = 0, reach = from;
    for (const Interval& interval : intervals) {
        const double start = std::max(interval.startMs, reach), end = std::min(interval.endMs, to);
        if (end > start) {
            covered += end - start;
            reach = end;
        }
    }
    return std::max(0.0, (to - from) - covered);
}

// copies: our copy's GPU intervals; empty where there were none (A, the paused baseline).
inline WaitSummary summarize(const std::vector<GameFrame>& frames, const std::vector<Interval>& calls,
                             const std::vector<Interval>& copies, bool withoutPrevious = false) {
    WaitSummary out;
    std::vector<double> waits, residuals, gpu;
    double first = 0, last = 0;
    size_t held = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (!frames[i].timed) continue;
        const double ready = frame_ready_ms(frames, i, withoutPrevious);
        const double wait = std::max(0.0, frames[i].gpuStartMs - ready);
        const double residual = wait > 0 ? uncovered_ms(ready, frames[i].gpuStartMs, copies) : 0;
        waits.push_back(wait);
        residuals.push_back(residual);
        gpu.push_back(frames[i].gpuEndMs - frames[i].gpuStartMs);
        if (wait > kWaitCountsMs) {
            ++out.waitsOver1Ms;
            if (residual <= kWaitCountsMs) ++out.explainedByCopy;
        }
        if (residual > kWaitCountsMs) {
            ++held;
            if (overlaps(ready, frames[i].gpuStartMs, calls)) ++out.heldInCalls;
        }
        if (out.frames == 0) first = frames[i].gpuEndMs;
        last = frames[i].gpuEndMs;
        ++out.frames;
    }
    out.waitP50 = percentile(waits, 0.5);
    out.waitP90 = percentile(waits, 0.9);
    out.waitP99 = percentile(waits, 0.99);
    out.waitMax = waits.empty() ? 0 : *std::max_element(waits.begin(), waits.end());
    out.residualP50 = percentile(residuals, 0.5);
    out.residualP90 = percentile(residuals, 0.9);
    out.residualP99 = percentile(residuals, 0.99);
    out.heldShare = out.frames ? static_cast<double>(held) / static_cast<double>(out.frames) : 0;
    out.gpuP50 = percentile(gpu, 0.5);
    out.gpuP90 = percentile(gpu, 0.9);
    if (out.frames > 1 && last > first)
        out.framesPerSecond = static_cast<double>(out.frames - 1) * 1000.0 / (last - first);
    return out;
}

// Display slots the runtime skipped, from the predicted display times xrWaitFrame gave (nanoseconds).
inline uint64_t missed_slots(int64_t previousNs, int64_t currentNs, int64_t periodNs) {
    if (previousNs <= 0 || periodNs <= 0 || currentNs <= previousNs) return 0;
    const double steps = static_cast<double>(currentNs - previousNs) / static_cast<double>(periodNs);
    return steps > 1.5 ? static_cast<uint64_t>(std::llround(steps)) - 1 : 0;
}

// The sessions on our own queue (B and C) and their frames.
struct OwnQueueInput {
    int tried = 0;
    int created = 0;  // xrCreateSession took the binding
    int setUp = 0;    // and its space and swapchains could be made
    int ran = 0;      // and it began and ended frames
    uint64_t framesTried = 0, framesEnded = 0;
    uint64_t shouldRender = 0, shown = 0;  // frames the runtime asked a picture for, and those shown
    std::string setupError;                // what failed after xrCreateSession, when something did
    std::string notStarted;                // why a phase on our queue could not even try a session
};

// One load level: B presenting, B paused (the baseline without any runtime call and without our copy) and A.
struct LoadResult {
    std::string name;
    bool haveA = false, havePaused = false, havePresenting = false;
    WaitSummary a, paused, presenting;
};

struct Verdict {
    std::string ownQueue;  // accepted, refused, unclear, not judged, not measured
    std::string ownReason;
    double shownShare = 0;
    std::string held;  // yes, no, unclear, not measured
    std::string heldReason;
    double heldMs = 0;  // B's p90 residual wait over the paused baseline, of the load the reason names
};

inline std::string percent(double share) {
    char text[16];
    std::snprintf(text, sizeof(text), "%.0f%%", share * 100);
    return text;
}

inline void decide_own_queue(const OwnQueueInput& in, Verdict& v) {
    v.shownShare = in.shouldRender ? static_cast<double>(in.shown) / static_cast<double>(in.shouldRender) : 0;
    const double endedShare =
        in.framesTried ? static_cast<double>(in.framesEnded) / static_cast<double>(in.framesTried) : 0;
    if (in.tried == 0) {
        v.ownQueue = "not measured";
        v.ownReason = in.notStarted.empty() ? "no session on our queue was tried" : in.notStarted;
    } else if (in.created == 0) {
        v.ownQueue = "refused";
        v.ownReason = "xrCreateSession refused our queue in the binding";
    } else if (in.setUp == 0) {
        v.ownQueue = "unclear";
        v.ownReason = "xrCreateSession took the binding, then the space or swapchains failed: " + in.setupError;
    } else if (in.ran == 0 || in.framesTried == 0) {
        v.ownQueue = "unclear";
        v.ownReason = "the session never ran";
    } else if (in.shouldRender == 0) {
        v.ownQueue = "not judged";
        v.ownReason = "the runtime asked for no pictures (headset not worn?)";
    } else if (endedShare < kShownShare) {
        v.ownQueue = "refused";
        v.ownReason = "xrEndFrame failed for " + percent(1 - endedShare) + " of the frames";
    } else if (v.shownShare < kShownShare) {
        v.ownQueue = "unclear";
        v.ownReason = "only " + percent(v.shownShare) + " of the frames the runtime asked for were shown";
    } else {
        v.ownQueue = "accepted";
        v.ownReason = "shown " + percent(v.shownShare) + " of the frames asked for";
        if (in.created < in.tried || in.setUp < in.created) v.ownReason += "; a later session on it could not be made";
    }
}

// yes 3, unclear 2, no 1: the worst load decides.
inline int held_rank(const std::string& held) {
    return held == "yes" ? 3 : held == "unclear" ? 2 : held == "no" ? 1 : 0;
}

inline void decide_held(const std::vector<LoadResult>& loads, Verdict& v) {
    v.held = "not measured";
    v.heldReason = "no load had both B and its paused baseline";
    for (const LoadResult& load : loads) {
        if (!load.havePaused || !load.havePresenting || load.paused.frames < kMinFrames ||
            load.presenting.frames < kMinFrames)
            continue;
        const double base = load.paused.waitP90;
        const double residualDelta = load.presenting.residualP90 - base;
        const double rawDelta = load.presenting.waitP90 - base;
        const double shareDelta = load.presenting.heldShare - load.paused.heldShare;
        std::string held, why;
        char text[320];
        std::snprintf(text, sizeof(text),
                      "%s: B p50/p90/p99 %.2f/%.2f/%.2f ms after our copy (raw p90 %.2f), held in %s of frames "
                      "(%zu in our release/xrEndFrame), paused baseline p90 %.2f ms",
                      load.name.c_str(), load.presenting.residualP50, load.presenting.residualP90,
                      load.presenting.residualP99, load.presenting.waitP90, percent(load.presenting.heldShare).c_str(),
                      load.presenting.heldInCalls, base);
        why = text;
        why += "; a wait at the same moment as our copy counts as ours";
        if (load.haveA && load.a.frames >= kMinFrames) {
            std::snprintf(text, sizeof(text), ", A (the game's queue in the binding) p90 %+.2f ms over it",
                          load.a.waitP90 - base);
            why += text;
        }
        if (base > kHeldThresholdMs) {
            held = "unclear";
            why += "; the baseline itself waits, so the card is busy with something else";
        } else if (residualDelta > kHeldThresholdMs && shareDelta > kHeldShare) {
            held = "yes";
        } else if (residualDelta > kHeldThresholdMs || shareDelta > kHeldShare) {
            held = "unclear";
            why += "; the longer waits are rare or short";
        } else {
            held = "no";
            if (rawDelta > kHeldThresholdMs) why += "; the waits over the baseline are our own copy's";
        }
        // The ms reported is the one of the load the reason names.
        if (held_rank(held) > held_rank(v.held) || (held == v.held && residualDelta > v.heldMs)) {
            v.held = held;
            v.heldReason = why;
            v.heldMs = residualDelta;
        }
    }
}

inline Verdict decide(const OwnQueueInput& own, const std::vector<LoadResult>& loads) {
    Verdict v;
    decide_own_queue(own, v);
    decide_held(loads, v);
    return v;
}

inline std::string verdict_line(const Verdict& v) {
    char held[32];
    std::snprintf(held, sizeof(held), "%.2f ms", v.heldMs);
    return "own queue: " + v.ownQueue + " (" + v.ownReason + "), game queue held up by the runtime: " + v.held + " (" +
           held + ": " + v.heldReason + ")";
}

}  // namespace simqvfr::queue_probe
