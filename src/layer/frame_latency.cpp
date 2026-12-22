#include "layer/frame_latency.h"

#include <mutex>

#include "layer/latency_stats.h"
#include "layer/xr_clock.h"
#include "log.h"

namespace simqvfr::layer {

namespace {

constexpr int64_t kWindowNs = 15'000'000'000;

std::mutex mutex;
LatencyStats window;
int64_t windowStart = 0;
bool windowTwoX = false;
XrTime pendingDisplay = 0;  // the game's last xrWaitFrame's display time, its frame not yet begun
bool pendingTwoX = false;
int64_t pendingExtraNs = 0;

// (mutex held) The window logged and restarted: every kWindowNs, and when the mode changes.
void flush(int64_t nowNs) {
    if (!window.empty())
        logf("latency (bridge off) %s: %.1f s: %s", windowTwoX ? "2x" : "full rate",
             static_cast<double>(nowNs - windowStart) / 1e9, window.text().c_str());
    window.clear();
    windowStart = nowNs;
}

void record(bool twoX, LatencyStats::Kind kind, int64_t ns, int64_t nowNs) {
    if (windowStart == 0) {
        windowStart = nowNs;
        windowTwoX = twoX;
    }
    if (twoX != windowTwoX || nowNs - windowStart >= kWindowNs) {
        flush(nowNs);
        windowTwoX = twoX;
    }
    window.add(kind, ns);
}

}  // namespace

void frame_latency_waited(XrTime display, bool twoX, int64_t extraNs) {
    std::lock_guard guard(mutex);
    pendingDisplay = display;
    pendingTwoX = twoX;
    pendingExtraNs = extraNs;
}

void frame_latency_began(int64_t beganNs) {
    int64_t offset = 0;
    std::lock_guard guard(mutex);
    const XrTime display = pendingDisplay;
    const int64_t extra = pendingExtraNs;
    pendingDisplay = 0;
    pendingExtraNs = 0;
    if (display <= 0 || !xr_clock::offset(offset))
        return;
    record(pendingTwoX, LatencyStats::Real, display + extra - (beganNs + offset), beganNs);
}

void frame_latency_end() {
    std::lock_guard guard(mutex);
    if (windowStart != 0)
        flush(xr_clock::qpc_ns());
    windowStart = 0;
    pendingDisplay = 0;
}

void frame_latency_generated(XrTime display, int64_t contentStartNs, int64_t pushNs) {
    int64_t offset = 0;
    if (display <= 0 || contentStartNs <= 0 || !xr_clock::offset(offset))
        return;
    const int64_t now = xr_clock::qpc_ns();
    std::lock_guard guard(mutex);
    record(true, LatencyStats::Generated, display - (contentStartNs + offset), now);
    window.add(LatencyStats::Push, pushNs);
}

}  // namespace simqvfr::layer
