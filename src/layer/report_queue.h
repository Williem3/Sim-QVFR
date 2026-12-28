// The session owns this FIFO. One consumer, a bounded backlog and a single teardown owner.
#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace simqvfr::layer {

template <class T, size_t Capacity>
class ReportQueue {
    static_assert(Capacity > 0);

  public:
    explicit ReportQueue(std::function<void(T&&)> consume) : consume_(std::move(consume)) {}
    ~ReportQueue() { stop(); }

    // Refusal leaves the snapshot with the caller. Never wait on a running report or evict an older window.
    bool submit(T&& report) {
        std::lock_guard guard(mutex_);
        if (closed_ || count_ == Capacity) return false;
        if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
        pending_[(front_ + count_) % Capacity].emplace(std::move(report));
        ++count_;
        wake_.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard guard(mutex_);
            closed_ = true;
        }
        wake_.notify_one();
    }

    void stop() {
        close();
        if (thread_.joinable()) thread_.join();
    }

  private:
    void run() {
        for (;;) {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return closed_ || count_; });
            if (!count_) return;
            T report = std::move(*pending_[front_]);
            pending_[front_].reset();
            front_ = (front_ + 1) % Capacity;
            --count_;
            lock.unlock();
            consume_(std::move(report));
        }
    }

    std::function<void(T&&)> consume_;
    std::array<std::optional<T>, Capacity> pending_;
    size_t front_ = 0, count_ = 0;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
    bool closed_ = false;
};

// The game's next wait can overlap the preceding frame's report snapshot.
inline std::mutex reportWaitMutex;
void report_session_start();

}  // namespace simqvfr::layer
