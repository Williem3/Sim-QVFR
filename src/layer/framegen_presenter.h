// Adaptive fill, step 1: the presenter spike ([experiment] framegen_presenter=1; a diagnostic, logs only). The layer
// owns the runtime's frame loop on a thread of its own: it waits for every display slot, begins it and ends it with
// the game's latest frame, or (the game late for that slot) the frame before again, a fill. The game runs free beside
// it: its xrWaitFrame returns once the presenter has started a slot newer than the game's last frame (so it never runs
// ahead of the refresh), with that slot's next display time; its xrBeginFrame doesn't reach the runtime; its xrEndFrame
// hands the frame over (deep-copied) instead of submitting it. What it proves before step 2 (each real frame warped to
// its own display moment, a pre-made fill for late ones): that the runtime's xrBeginFrame and xrEndFrame from a thread
// that isn't the game's work on this runtime and graphics API (D3D11: the device's immediate context made thread-safe,
// ID3D11Multithread), and how late in a slot a game frame can still make it (the cutoff).
//
// FramegenPresenter is that, apart from the layer (tests/framegen_test.cpp runs it against a fake runtime on a real
// clock). The frame handed over is opaque here: the layer's deep copy, behind a shared_ptr.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "xr.h"

namespace simqvfr::layer {

class FramegenPresenter {
public:
    using Clock = std::function<int64_t()>;  // monotonic, ns
    struct Runtime {
        std::function<XrResult(XrFrameState& state)> wait;  // the runtime's xrWaitFrame
        std::function<XrResult()> begin;                    // its xrBeginFrame
        // Its xrEndFrame for a slot at `displayTime` with frame `frame` (null: no frame yet, an empty one).
        std::function<XrResult(const std::shared_ptr<void>& frame, XrTime displayTime)> end;
        std::function<void()> started;  // optional: first, on the presenter's thread (the layer notes its id)
    };
    struct Stats {
        uint64_t slots = 0, real = 0, fills = 0, empty = 0;  // slots ended: with a new game frame, a repeat, nothing
        uint64_t waitErrors = 0, beginErrors = 0, endErrors = 0;
        uint64_t skipped = 0;          // slots the runtime's display times skipped (past 1.5 periods apart)
        uint64_t gameFrames = 0;       // frames the game handed over
        uint64_t gameFramesLost = 0;   // handed over and replaced by a newer one before any slot took them
        int64_t beginNs = 0, beginMaxNs = 0, endNs = 0, endMaxNs = 0;  // the runtime's xrBeginFrame, xrEndFrame
        int64_t readyToEndNs = 0, readyToEndMaxNs = 0;  // a real frame: handed over -> its slot's xrEndFrame began
        int64_t lateReadyNs = 0;  // summed: real frames handed over after their slot's wait returned (how late)
        uint64_t lateReady = 0;   // ... how many
        int64_t gameWaitNs = 0;   // the game's xrWaitFrame holds, summed
        int lastError = 0;
    };

    explicit FramegenPresenter(Clock clock) : clock_(std::move(clock)) {}
    FramegenPresenter(const FramegenPresenter&) = delete;
    FramegenPresenter& operator=(const FramegenPresenter&) = delete;
    ~FramegenPresenter() {
        if (thread_.joinable())
            thread_.detach();  // a DLL's globals go under the loader lock: stop() joins it
    }

    bool running() const { return running_.load(); }

    void start(Runtime rt) {
        stop();
        std::lock_guard guard(mutex_);
        rt_ = std::move(rt);
        stopping_ = false;
        slotTime_ = 0;
        slotSeq_ = 0;
        running_ = true;
        thread_ = std::thread([this] { loop(); });
    }

    // Ends the loop after its slot in flight (begun slots are always ended), joins it.
    void stop() {
        {
            std::lock_guard guard(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
        running_ = false;
    }

    // The game's xrWaitFrame: holds until a slot newer than the game's last is under way (at most `limitMs`), then the
    // state for the game's frame: the slot after it. False: none came (the presenter stopped, or the limit).
    bool game_wait(XrFrameState& state, int limitMs = 200) {
        const int64_t t0 = clock_();
        std::unique_lock lock(mutex_);
        const bool ok = cv_.wait_for(lock, std::chrono::milliseconds(limitMs),
                                     [this] { return stopping_ || slotSeq_ > gameSeq_; });
        stats_.gameWaitNs += clock_() - t0;
        if (!ok || stopping_ || slotSeq_ == 0)
            return false;
        gameSeq_ = slotSeq_;
        state.predictedDisplayTime = slotTime_ + slotPeriod_;
        state.predictedDisplayPeriod = slotPeriod_;
        state.shouldRender = slotRender_;
        return true;
    }

    // The game's xrEndFrame: its frame handed over (the next slot to end takes it).
    void game_end(std::shared_ptr<void> frame) {
        std::lock_guard guard(mutex_);
        if (latest_ && latestSeq_ != takenSeq_)
            ++stats_.gameFramesLost;
        latest_ = std::move(frame);
        latestReadyNs_ = clock_();
        ++latestSeq_;
        ++stats_.gameFrames;
        if (slotWokeNs_ > 0 && latestReadyNs_ > slotWokeNs_ && !slotTaken_) {  // after this slot's wait returned
            ++stats_.lateReady;
            stats_.lateReadyNs += latestReadyNs_ - slotWokeNs_;
        }
    }

    Stats take_stats() {
        std::lock_guard guard(mutex_);
        const Stats s = stats_;
        stats_ = {};
        return s;
    }

private:
    static void add(int64_t v, int64_t& sum, int64_t& max) {
        sum += v;
        max = std::max(max, v);
    }

    void loop() {
        if (rt_.started)
            rt_.started();
        XrTime lastDisplay = 0;
        for (;;) {
            {
                std::lock_guard guard(mutex_);
                if (stopping_)
                    break;
            }
            XrFrameState s{XR_TYPE_FRAME_STATE};
            const XrResult w = rt_.wait(s);
            const int64_t woke = clock_();
            if (XR_FAILED(w)) {
                std::unique_lock guard(mutex_);
                ++stats_.waitErrors;
                stats_.lastError = w;
                if (stopping_)
                    break;
                guard.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));  // a session not running: not a busy loop
                continue;
            }
            {
                std::lock_guard guard(mutex_);
                if (lastDisplay > 0 && s.predictedDisplayPeriod > 0 &&
                    s.predictedDisplayTime - lastDisplay > s.predictedDisplayPeriod + s.predictedDisplayPeriod / 2)
                    ++stats_.skipped;
                lastDisplay = s.predictedDisplayTime;
                slotTime_ = s.predictedDisplayTime;
                slotPeriod_ = s.predictedDisplayPeriod;
                slotRender_ = s.shouldRender;
                slotWokeNs_ = woke;
                slotTaken_ = false;
                ++slotSeq_;
            }
            cv_.notify_all();  // the game may start its frame for the slot after this one
            const int64_t b0 = clock_();
            const XrResult b = rt_.begin();
            const int64_t b1 = clock_();
            std::shared_ptr<void> frame;
            bool real = false;
            {
                std::lock_guard guard(mutex_);
                add(b1 - b0, stats_.beginNs, stats_.beginMaxNs);
                if (XR_FAILED(b)) {
                    ++stats_.beginErrors;
                    stats_.lastError = b;
                    continue;  // nothing begun: nothing to end
                }
                frame = latest_;
                real = latest_ && latestSeq_ != takenSeq_;
                if (real) {
                    takenSeq_ = latestSeq_;
                    add(b1 - latestReadyNs_, stats_.readyToEndNs, stats_.readyToEndMaxNs);
                }
                slotTaken_ = true;
            }
            const XrResult e = rt_.end(frame, s.predictedDisplayTime);
            const int64_t e1 = clock_();
            std::lock_guard guard(mutex_);
            add(e1 - b1, stats_.endNs, stats_.endMaxNs);
            ++stats_.slots;
            if (XR_FAILED(e)) {
                ++stats_.endErrors;
                stats_.lastError = e;
            }
            if (!frame)
                ++stats_.empty;
            else if (real)
                ++stats_.real;
            else
                ++stats_.fills;
        }
        running_ = false;
    }

    Clock clock_;
    Runtime rt_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    XrTime slotTime_ = 0;
    XrDuration slotPeriod_ = 0;
    XrBool32 slotRender_ = XR_TRUE;
    uint64_t slotSeq_ = 0, gameSeq_ = 0;
    int64_t slotWokeNs_ = 0;
    bool slotTaken_ = false;
    std::shared_ptr<void> latest_;
    uint64_t latestSeq_ = 0, takenSeq_ = 0;
    int64_t latestReadyNs_ = 0;
    Stats stats_;
};

}  // namespace simqvfr::layer
