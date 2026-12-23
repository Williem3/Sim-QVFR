// The runtime's xrWaitFrame, started before the xrEndFrame of the frame before: SteamVR then begins the frame a good part
// of a refresh earlier. No lock is held across it.
//
// Ported from AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "xr.h"

namespace simqvfr::layer::framegen_paced {

class EarlyWait {
  public:
    void start(PFN_xrWaitFrame wait, XrSession session) {
        std::lock_guard lock(m_);
        if (!thread_.joinable()) {
            quit_ = false;
            thread_ = std::thread([this] { run(); });
        }
        wait_ = wait;
        session_ = session;
        requested_ = true;
        done_ = false;
        cv_.notify_all();
    }
    // False: it has not returned within `limitMs`.
    bool join(XrFrameState& state, XrResult& result, int limitMs) {
        std::unique_lock lock(m_);
        if (!cv_.wait_for(lock, std::chrono::milliseconds(limitMs), [this] { return done_; })) return false;
        done_ = false;
        state = state_;
        result = result_;
        return true;
    }
    void stop() {
        {
            std::lock_guard lock(m_);
            quit_ = true;
            cv_.notify_all();
        }
        if (thread_.joinable()) thread_.join();
    }

  private:
    void run() {
        SetThreadDescription(GetCurrentThread(), L"Sim-QVFR paced frame generation wait");
        std::unique_lock lock(m_);
        for (;;) {
            cv_.wait(lock, [this] { return quit_ || requested_; });
            if (!requested_) return;
            requested_ = false;
            const PFN_xrWaitFrame wait = wait_;
            const XrSession session = session_;
            lock.unlock();
            XrFrameState s{XR_TYPE_FRAME_STATE};
            const XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
            const XrResult r = wait(session, &info, &s);
            lock.lock();
            state_ = s;
            result_ = r;
            done_ = true;
            cv_.notify_all();
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::thread thread_;
    PFN_xrWaitFrame wait_ = nullptr;
    XrSession session_ = XR_NULL_HANDLE;
    bool quit_ = false, requested_ = false, done_ = false;
    XrFrameState state_{XR_TYPE_FRAME_STATE};
    XrResult result_ = XR_SUCCESS;
};

}  // namespace simqvfr::layer::framegen_paced
