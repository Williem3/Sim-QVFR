// The queue probe's arithmetic, without D3D12 or OpenXR, so --self-test can check it: when a game frame's GPU
// work waited, whether that wait sat in a runtime call of ours, the summary of a segment, and the final verdict.
// All times are milliseconds on the CPU's clock (QueryPerformanceCounter), from the start of the run.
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

// A CPU interval of a runtime call (xrReleaseSwapchainImage, xrEndFrame).
struct CallWindow {
    double startMs = 0;
    double endMs = 0;
};

// What the waits of a segment's game frames add up to.
struct WaitSummary {
    size_t frames = 0;
    double waitP50 = 0, waitP90 = 0, waitMax = 0;  // GPU start - max(submit, previous frame's GPU end)
    double gpuP50 = 0, gpuP90 = 0;                 // GPU end - GPU start
    size_t waitsOver1Ms = 0;
    size_t waitsInCalls = 0;  // waits over 1 ms that overlap a release or an xrEndFrame of ours
    double framesPerSecond = 0;
};

// A wait shorter than this is the GPU's own scheduling, not a hold.
constexpr double kWaitCountsMs = 1.0;
// How much longer B's p90 wait may be than its paused baseline before the runtime is said to hold the game queue.
constexpr double kHeldThresholdMs = 1.0;

inline double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const double position = fraction * static_cast<double>(values.size() - 1);
    const size_t low = static_cast<size_t>(position);
    const size_t high = std::min(low + 1, values.size() - 1);
    const double weight = position - static_cast<double>(low);
    return values[low] * (1 - weight) + values[high] * weight;
}

// How long frame i's work waited on a free queue: a frame submitted while the previous one still ran is not held,
// it is queued behind its own work. withoutPrevious (the self-test's control) drops that rule.
inline double frame_wait_ms(const std::vector<GameFrame>& frames, size_t i, bool withoutPrevious = false) {
    double ready = frames[i].submitMs;
    if (!withoutPrevious && i > 0 && frames[i - 1].timed) ready = std::max(ready, frames[i - 1].gpuEndMs);
    return std::max(0.0, frames[i].gpuStartMs - ready);
}

inline bool overlaps(double startMs, double endMs, const std::vector<CallWindow>& calls) {
    for (const CallWindow& call : calls)
        if (call.startMs < endMs && call.endMs > startMs) return true;
    return false;
}

inline WaitSummary summarize(const std::vector<GameFrame>& frames, const std::vector<CallWindow>& calls,
                             bool withoutPrevious = false) {
    WaitSummary out;
    std::vector<double> waits, gpu;
    double first = 0, last = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (!frames[i].timed) continue;
        const double wait = frame_wait_ms(frames, i, withoutPrevious);
        waits.push_back(wait);
        gpu.push_back(frames[i].gpuEndMs - frames[i].gpuStartMs);
        if (wait > kWaitCountsMs) {
            ++out.waitsOver1Ms;
            if (overlaps(frames[i].gpuStartMs - wait, frames[i].gpuStartMs, calls)) ++out.waitsInCalls;
        }
        if (out.frames == 0) first = frames[i].gpuEndMs;
        last = frames[i].gpuEndMs;
        ++out.frames;
    }
    out.waitP50 = percentile(waits, 0.5);
    out.waitP90 = percentile(waits, 0.9);
    out.waitMax = waits.empty() ? 0 : *std::max_element(waits.begin(), waits.end());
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

// The inputs of the final verdict, one per load level.
struct LoadResult {
    double loadMs = 0;
    bool havePaused = false, havePresenting = false;
    WaitSummary paused;      // B with the runtime's frame loop paused: the true baseline
    WaitSummary presenting;  // B with our presenter running
};

struct Verdict {
    std::string ownQueue;  // "accepted", "refused", "not tested"
    std::string held;      // "yes", "no", "not measured"
    double heldMs = 0;     // the largest p90 wait over the paused baseline
};

// Sessions on our queue: tried, created (xrCreateSession took the binding) and ran (began and showed frames);
// framesTried/framesEnded: their xrEndFrame calls.
inline Verdict decide(int tried, int created, int ran, uint64_t framesTried, uint64_t framesEnded,
                      const std::vector<LoadResult>& loads) {
    Verdict v;
    if (tried == 0)
        v.ownQueue = "not tested";
    else if (created == 0)
        v.ownQueue = "refused";
    else if (ran == 0 || framesTried == 0)
        v.ownQueue = "not tested (the session never ran)";
    else if (framesEnded * 10 < framesTried * 9)
        v.ownQueue = "refused (xrEndFrame failed)";
    else if (created < tried)
        v.ownQueue = "accepted (but a later session on it could not be made)";
    else
        v.ownQueue = "accepted";
    bool measured = false;
    for (const LoadResult& load : loads) {
        if (!load.havePaused || !load.havePresenting || load.paused.frames < 10 || load.presenting.frames < 10)
            continue;
        measured = true;
        v.heldMs = std::max(v.heldMs, load.presenting.waitP90 - load.paused.waitP90);
    }
    v.held = !measured ? "not measured" : v.heldMs > kHeldThresholdMs ? "yes" : "no";
    v.heldMs = std::max(0.0, v.heldMs);
    return v;
}

inline std::string verdict_line(const Verdict& v) {
    char text[200];
    std::snprintf(text, sizeof(text), "own queue: %s, game queue held up by the runtime: %s (%.2f ms)",
                  v.ownQueue.c_str(), v.held.c_str(), v.heldMs);
    return text;
}

}  // namespace simqvfr::queue_probe
