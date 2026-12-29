// How the queue probe runs its phases and turns them into a verdict and an exit code, apart from OpenXR and
// Direct3D, so --self-test can drive it with fakes: a phase that can't start (no headset), one whose thread is stuck in
// the runtime, a teardown that hangs.
// Exit codes: 0 done; 2 phase B never got a session (or the run was refused before it); 3 a thread stuck in the
// runtime; 4 a crash; 5 the OpenXR teardown hung.
#pragma once

#include "probe_phases.h"
#include "probe_stats.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace simqvfr::queue_probe {

constexpr int kExitDone = 0;
constexpr int kExitNotStarted = 2;
constexpr int kExitStuck = 3;
constexpr int kExitTeardownHung = 5;
constexpr unsigned kTeardownMs = 5000;

// Calls onTimeout if it is armed and not disarmed (destroyed) within timeoutMs: armed before a session, a device or
// an instance is torn down, so a layer or runtime that hangs there can't keep the window open for good.
class TeardownWatchdog {
  public:
    TeardownWatchdog(unsigned timeoutMs, std::function<void()> onTimeout)
        : state_(std::make_shared<State>()), timeoutMs_(timeoutMs) {
        state_->onTimeout = std::move(onTimeout);
    }
    ~TeardownWatchdog() {
        if (state_->event) SetEvent(state_->event);
    }
    TeardownWatchdog(const TeardownWatchdog&) = delete;
    TeardownWatchdog& operator=(const TeardownWatchdog&) = delete;
    void arm() {
        if (armed_ || !state_->event) return;
        armed_ = true;
        std::shared_ptr<State> state = state_;
        const unsigned timeoutMs = timeoutMs_;
        std::thread([state, timeoutMs] {
            if (WaitForSingleObject(state->event, timeoutMs) == WAIT_TIMEOUT) state->onTimeout();
        }).detach();
    }
    bool armed() const { return armed_; }

  private:
    struct State {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::function<void()> onTimeout;
        ~State() {
            if (event) CloseHandle(event);
        }
    };
    std::shared_ptr<State> state_;
    unsigned timeoutMs_;
    bool armed_ = false;
};

// One phase: start() makes the instance and device ("" or why it could not); body() runs it; onResult(result) logs
// the verdict so far before anything is torn down; then teardown() destroys what start() made, or, when a thread of
// ours is stuck inside the runtime, keep() leaves it all alive for the process's end.
template <typename Start, typename Body, typename OnResult, typename Teardown, typename Keep>
PhaseResult phase_with(char phase, Start start, Body body, OnResult onResult, Teardown teardown, Keep keep) {
    PhaseResult result;
    result.phase = phase;
    const std::string why = start();
    if (!why.empty()) {
        result.notStarted = why;
        onResult(result);
        teardown();
        return result;
    }
    result = body();
    result.phase = phase;
    result.started = true;
    onResult(result);
    if (result.abandoned)
        keep();
    else
        teardown();
    return result;
}

// The phases in order; stops after one that could not start or got stuck.
inline std::vector<PhaseResult> run_phases(const std::string& order,
                                           const std::function<PhaseResult(char, std::vector<PhaseResult>&)>& one,
                                           const std::function<bool()>& cancelled) {
    std::vector<PhaseResult> phases;
    for (char phase : order) {
        if (phase != 'A' && phase != 'B' && phase != 'C') continue;
        if (cancelled()) break;
        phases.push_back(one(phase, phases));
        if (!phases.back().started || phases.back().abandoned) break;
    }
    return phases;
}

inline int exit_code(const std::vector<PhaseResult>& phases) {
    for (const PhaseResult& result : phases)
        if (result.abandoned) return kExitStuck;
    for (const PhaseResult& result : phases)
        if (result.phase == 'B') return result.started ? kExitDone : kExitNotStarted;
    return kExitNotStarted;
}

inline const Segment* find_segment(const std::vector<PhaseResult>& phases, char phase, size_t load, bool paused) {
    for (const PhaseResult& result : phases)
        if (result.phase == phase)
            for (const Segment& segment : result.segments)
                if (segment.loadIndex == load && segment.paused == paused && segment.endMs > segment.startMs)
                    return &segment;
    return nullptr;
}

// Only phases that started count; one that couldn't start gives its reason instead.
inline OwnQueueInput own_queue_input(const std::vector<PhaseResult>& phases) {
    OwnQueueInput own;
    for (const PhaseResult& result : phases) {
        if (result.phase == 'A') continue;
        if (!result.started) {
            if (own.notStarted.empty()) own.notStarted = result.notStarted;
            continue;
        }
        ++own.tried;
        own.created += result.made ? 1 : 0;
        own.setUp += result.made && result.setUp ? 1 : 0;
        own.ran += result.begun && result.framesTried > 0 ? 1 : 0;
        own.framesTried += result.framesTried;
        own.framesEnded += result.framesEnded;
        own.shouldRender += result.shouldRender;
        own.shown += result.shown;
        if (own.setupError.empty()) own.setupError = result.setupError;
    }
    return own;
}

inline std::vector<LoadResult> load_results(const std::vector<PhaseResult>& phases,
                                            const std::vector<double>& loadShares) {
    std::vector<LoadResult> loads;
    for (size_t load = 0; load < loadShares.size(); ++load) {
        LoadResult entry;
        char name[32];
        std::snprintf(name, sizeof(name), "load %.0f%%", loadShares[load] * 100);
        entry.name = name;
        const Segment* paused = find_segment(phases, 'B', load, true);
        const Segment* presenting = find_segment(phases, 'B', load, false);
        const Segment* a = find_segment(phases, 'A', load, false);
        entry.havePaused = paused != nullptr;
        entry.havePresenting = presenting != nullptr;
        entry.haveA = a != nullptr;
        if (paused) entry.paused = paused->game;
        if (presenting) entry.presenting = presenting->game;
        if (a) entry.a = a->game;
        loads.push_back(entry);
    }
    return loads;
}

inline std::string verdict_of(const std::vector<PhaseResult>& phases, const std::vector<double>& loadShares) {
    return verdict_line(decide(own_queue_input(phases), load_results(phases, loadShares)));
}

}  // namespace simqvfr::queue_probe
