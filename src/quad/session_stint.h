// The session record's numbers over a stint: the driving between two settings changes, with the report windows
// (900 frames, ~10 s each) the headset menu was open in left out. The launcher's Diagnostics compares stints, so a
// change made in the headset gets its own record, and the numbers cover the whole stint, not its last ten seconds.
// Pure: the layer feeds it each report window (layer/reports.cpp) and writes what it holds.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "gpu_need.h"
#include "osd.h"

namespace simqvfr {

// One report window: the game's frame intervals (ms), the display period, the runtime's slow frames in it, and the
// render thread's CPU and the GPU per frame, the GPU's busy share and the cores in use (-1: not measured).
struct StintWindow {
    const std::vector<float>* interval = nullptr;
    double periodMs = 0;
    uint64_t slowFrames = 0;  // frames the runtime gave a longer display period (half rate or slower)
    double cpuMs = -1, gpuMs = -1, gpuBusy = -1, cores = -1;
    // The busiest game thread's time per frame (its share of a core times the frame, the spinners cpu_load_spins knows
    // left out; -1 not measured), and the frames the layer's frame generation made in this window.
    double threadMs = -1;
    uint64_t generated = 0;
    double gpuGame = -1;  // the game's own share of the GPU, percent (-1 not known)
};

// Frames the headset shows per game frame in a window: 2 when the layer's frame generation ran for most of it (one
// generated frame per game frame), else 1. Neither engine gives the game a doubled period, so at 2x the game's own
// frames are two periods long on time.
inline int stint_frames_shown(uint64_t generated, size_t gameFrames) {
    return gameFrames > 0 && generated * 2 >= gameFrames ? 2 : 1;
}

// The optimizer and the overlay sample different windows. Only use the optimizer's own frame counts here.
inline void optimizer_cadence(OsdInput& in, uint64_t generated, double refreshHz) {
    in.fgMultiplier = stint_frames_shown(generated, in.frames.size());
    in.fgOwn = in.fgMultiplier == 2;
    in.fg = in.fgOwn ? OsdFg::On : OsdFg::Off;
    in.refreshMs = in.fgOwn && refreshHz > 0 ? 1000.0 / refreshHz : -1;
}

// A window's generated frames from the engines' counts over it: the core engine's slots, and the paced engine's
// refreshes that showed something new past its game frames (it counts game frames it never showed, so never below 0).
inline uint64_t stint_generated(uint64_t coreSlots, uint64_t pacedGame, uint64_t pacedShown) {
    return coreSlots + (pacedShown > pacedGame ? pacedShown - pacedGame : 0);
}

// A stint's numbers, as the session summary has them.
struct StintNumbers {
    int index = 0;  // 1 the session's first stint
    double seconds = 0, fps = 0, frameP50 = 0, frameP90 = 0, latePercent = 0, halfRatePercent = 0, periodMs = 0;
    double cpuMs = -1, gpuMs = -1, gpuBusy = -1, cores = -1;
    // The game's frame budget: the display period times the frames shown per game frame, frame-weighted (0 unknown);
    // the busiest game thread's time per frame (-1 not measured).
    double budgetMs = 0;
    double threadMs = -1;
    double gpuNeedMs = -1;  // what the GPU must get done inside one budget (gpu_need.h), frame-weighted; -1 not known
};

class SessionStint {
public:
    // The frames a stint keeps for its percentiles, a sample: past it, every other one is dropped and later windows add
    // every other frame (then every fourth, ...), so the sample stays even over the stint. Small, since the percentiles
    // are taken on the render thread every report (~10 s): ~0.1 ms at this size.
    static constexpr size_t kMaxFrames = 1u << 14;

    // A window of the stint whose settings are `generation`. A new generation starts the next stint and drops this
    // window (its frames ran under both settings); `menuOpen` drops it too (the menu's frames aren't the drive's).
    void add(uint32_t generation, bool menuOpen, const StintWindow& w) {
        if (generation != generation_) {
            generation_ = generation;
            if (frames_ > 0)
                ++index_;
            clear();
            return;
        }
        if (menuOpen || !w.interval || w.interval->empty())
            return;
        double sum = 0;
        size_t late = 0, doubleIntervals = 0;
        for (const float i : *w.interval) {
            sum += i;
            if (w.periodMs > 0) {
                const long slots = std::lround(i / w.periodMs);
                doubleIntervals += slots == 2;
                late += slots > 2;
            }
        }
        // Automatic can switch within the window. Totals don't locate individual generated slots, so count
        // at least the double intervals left uncovered even if every generated frame landed on one of them.
        const size_t generated = static_cast<size_t>(std::min<uint64_t>(w.generated, w.interval->size()));
        late += doubleIntervals - std::min(doubleIntervals, generated);
        const double n = static_cast<double>(w.interval->size());
        const double budget = w.periodMs * (1 + static_cast<double>(generated) / n);
        frames_ += w.interval->size();
        ms_ += sum;
        late_ += late;
        slow_ += w.slowFrames;
        periodMs_ = w.periodMs;
        for (const float i : *w.interval)
            if (sampled_++ % stride_ == 0)
                intervals_.push_back(i);
        if (intervals_.size() > kMaxFrames) {  // every other one: the percentiles keep their place
            size_t k = 0;
            for (size_t i = 0; i < intervals_.size(); i += 2)
                intervals_[k++] = intervals_[i];
            intervals_.resize(k);
            stride_ *= 2;
        }
        const auto mean = [n](Mean& m, double v) {
            if (v >= 0) {
                m.sum += v * n;
                m.frames += n;
            }
        };
        mean(cpu_, w.cpuMs);
        mean(gpu_, w.gpuMs);
        mean(busy_, w.gpuBusy);
        mean(cores_, w.cores);
        if (w.periodMs > 0)
            mean(budget_, budget);
        mean(thread_, w.threadMs);
        mean(need_, gpu_need_ms(w.gpuBusy, w.gpuGame, sum / n, budget));
    }

    // Whether it has numbers yet (a stint just begun, or the menu open the whole time: none).
    bool known() const { return frames_ > 0 && ms_ > 0; }

    StintNumbers numbers() const {
        StintNumbers s;
        s.index = index_;
        if (!known())
            return s;
        const double n = static_cast<double>(frames_);
        s.seconds = ms_ / 1000;
        s.fps = 1000 * n / ms_;
        percentiles(s.frameP50, s.frameP90);
        s.latePercent = 100.0 * static_cast<double>(late_) / n;
        s.halfRatePercent = std::min(100.0, 100.0 * static_cast<double>(slow_) / n);
        s.periodMs = periodMs_;
        s.cpuMs = cpu_.value();
        s.gpuMs = gpu_.value();
        s.gpuBusy = busy_.value();
        s.cores = cores_.value();
        s.budgetMs = std::max(0.0, budget_.value());
        s.threadMs = thread_.value();
        s.gpuNeedMs = need_.value();
        return s;
    }

private:
    struct Mean {
        double sum = 0, frames = 0;
        double value() const { return frames > 0 ? sum / frames : -1; }
    };

    void clear() {
        intervals_.clear();
        frames_ = late_ = slow_ = 0;
        sampled_ = 0;
        stride_ = 1;
        ms_ = periodMs_ = 0;
        cpu_ = gpu_ = busy_ = cores_ = budget_ = thread_ = need_ = {};
    }

    void percentiles(double& p50, double& p90) const {
        std::vector<float> v = intervals_;
        p50 = p90 = 0;
        if (v.empty())
            return;
        const auto rank = [&](double p) { return std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size()))); };
        const auto mid = v.begin() + static_cast<std::ptrdiff_t>(rank(0.5)), high = v.begin() + static_cast<std::ptrdiff_t>(rank(0.9));
        std::nth_element(v.begin(), mid, v.end());
        p50 = *mid;
        std::nth_element(mid, high, v.end());  // above the median: the 90th percentile's rank is there
        p90 = *high;
    }

    uint32_t generation_ = 0;
    int index_ = 1;
    std::vector<float> intervals_;
    size_t frames_ = 0, late_ = 0;
    uint64_t slow_ = 0, sampled_ = 0, stride_ = 1;
    double ms_ = 0, periodMs_ = 0;
    Mean cpu_, gpu_, busy_, cores_, budget_, thread_, need_;
};

// What limited a stint (the session summary's verdict). GpuLate: frames late with the work the GPU must do inside one
// budget past it and longer than the CPU's time, under Gpu's 95% busy.
enum class SessionLimit { Gpu, Cpu, HalfRate, GpuLate, Pacing, None };

// The verdict, in this order: the whole GPU 95% busy; the render thread at 90% of the budget; the runtime's half rate;
// frames late with the GPU's need past the budget and longer than the CPU's time; frames late with neither; else
// headroom. The GPU-late rule exists because Windows' engine counter can read a saturated GPU under 95%, and a
// GPU-limited game is late without being held in xrWaitFrame. GPU when the work it must do inside one budget (the
// game's own per frame plus the rest's per refresh: gpu_need.h; the whole GPU's time when the game's share is not
// known) is past the budget and longer than the CPU's time; never without a CPU time. It compares against both CPU
// times: the session has no render-thread work span, so the busiest game thread stands in for a CPU limit outside the
// render thread. The sampler leaves the spinners it knows by name out of it (probe/cpu_load.h cpu_load_spins); one it
// doesn't know only holds the verdict at Pacing.
inline SessionLimit session_limit(const StintNumbers& s) {
    const double budget = s.budgetMs > 0 ? s.budgetMs : s.periodMs;
    if (s.gpuBusy >= 95)
        return SessionLimit::Gpu;
    if (s.cpuMs >= 0 && s.cpuMs >= 0.9 * budget)
        return SessionLimit::Cpu;
    if (s.halfRatePercent >= 1)
        return SessionLimit::HalfRate;
    const double need = s.gpuNeedMs >= 0 ? s.gpuNeedMs : s.gpuMs;
    const double cpu = std::max(s.cpuMs, s.threadMs);
    if (s.latePercent > 5 && budget > 0 && cpu >= 0 && need > budget && need > cpu)
        return SessionLimit::GpuLate;
    if (s.latePercent > 5)
        return SessionLimit::Pacing;
    return SessionLimit::None;
}

// The words runtime.ini carries (session_limited): the launcher translates and compares them, so they never change.
inline const wchar_t* session_limit_text(SessionLimit l) {
    switch (l) {
    case SessionLimit::Gpu:
    case SessionLimit::GpuLate:
        return L"GPU";
    case SessionLimit::Cpu:
        return L"CPU (render thread)";
    case SessionLimit::HalfRate:
        return L"Pacing (the runtime ran the game at half rate)";
    case SessionLimit::Pacing:
        return L"Pacing (frames late, neither saturated)";
    case SessionLimit::None:
        break;
    }
    return L"Neither (headroom)";
}

// Why the verdict was chosen, with its numbers: ASCII English for the log only.
inline std::string session_limit_reason(const StintNumbers& s, SessionLimit l) {
    const double budget = s.budgetMs > 0 ? s.budgetMs : s.periodMs;
    const double need = s.gpuNeedMs >= 0 ? s.gpuNeedMs : s.gpuMs;
    char text[320] = {};
    switch (l) {
    case SessionLimit::Gpu:
        snprintf(text, sizeof(text), "the GPU %.0f%% busy", s.gpuBusy);
        break;
    case SessionLimit::Cpu:
        snprintf(text, sizeof(text), "the render thread %.2f ms of the %.2f ms budget", s.cpuMs, budget);
        break;
    case SessionLimit::HalfRate:
        snprintf(text, sizeof(text), "%.1f%% of frames at half rate or slower", s.halfRatePercent);
        break;
    case SessionLimit::GpuLate:
        snprintf(text, sizeof(text),
                 "%.1f%% of frames late: GPU %.2f ms over the %.2f ms budget (all its work %.2f ms a frame), CPU "
                 "%.2f ms (render thread %.2f, busiest game thread %.2f); the GPU %.0f%% busy",
                 s.latePercent, need, budget, s.gpuMs, std::max(s.cpuMs, s.threadMs), s.cpuMs, s.threadMs, s.gpuBusy);
        break;
    case SessionLimit::Pacing:
        snprintf(text, sizeof(text),
                 "%.1f%% of frames late: GPU %.2f ms (all its work %.2f ms a frame) and CPU %.2f ms (render thread "
                 "%.2f, busiest game thread %.2f) of the %.2f ms budget; the GPU %.0f%% busy",
                 s.latePercent, need, s.gpuMs, std::max(s.cpuMs, s.threadMs), s.cpuMs, s.threadMs, budget, s.gpuBusy);
        break;
    case SessionLimit::None:
        snprintf(text, sizeof(text), "%.1f%% of frames late", s.latePercent);
        break;
    }
    return text;
}

}  // namespace simqvfr
