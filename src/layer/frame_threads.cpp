// [experiment] frame_threads_log (0 by default): which of the game's threads call xrWaitFrame, xrBeginFrame,
// xrEndFrame and xrAcquire/Wait/ReleaseSwapchainImage, whether its images are acquired before or after the frame's
// xrBeginFrame, how many images of one chain it holds at once, and whether its begin and end always share a thread:
// what the frame generator's pacing has to fit. A summary after the first 5 s of frames, then once a second at most
// when one of the facts changes.
#include "layer/frame_threads.h"

#include <windows.h>

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <string>

#include "layer/layer.h"
#include "log.h"

namespace simqvfr::layer {

namespace {

std::atomic<bool> on{false};
constexpr const char* kNames[] = {"xrWaitFrame",          "xrBeginFrame",
                                  "xrEndFrame",           "xrAcquireSwapchainImage",
                                  "xrWaitSwapchainImage", "xrReleaseSwapchainImage"};
static_assert(std::size(kNames) == static_cast<size_t>(FrameCall::kCount), "a name per call");

struct State {
    std::mutex lock;
    std::set<DWORD> threads[static_cast<int>(FrameCall::kCount)];
    bool begun = false;  // (between the game's xrBeginFrame and its xrEndFrame)
    DWORD beginThread = 0;
    uint64_t before = 0, after = 0;
    std::map<XrSwapchain, uint32_t> held;  // (acquired, not released yet)
    uint32_t mostHeld = 0;
    bool oneThread = true;
    uint64_t firstMs = 0, saidMs = 0, summaryAfterMs = 5000;
    std::string saidKey;
    uint32_t lines = 0;
} st;

std::string summary_key() {  // (st.lock held) the facts the line says, for "on a change"
    std::string k;
    for (const auto& t : st.threads)
        k += std::to_string(t.size()) + "," + (t.empty() ? "0" : std::to_string(*t.begin())) + ";";
    k += std::to_string(st.before > 0) + std::to_string(st.after > 0) + std::to_string(st.mostHeld) +
         std::to_string(st.oneThread);
    return k;
}
void say_summary(bool first) {  // (st.lock held)
    std::string per;
    for (int i = 0; i < static_cast<int>(FrameCall::kCount); ++i) {
        per += per.empty() ? "" : ", ";
        per += kNames[i];
        per += " on";
        if (st.threads[i].empty()) per += " none seen";
        for (const DWORD t : st.threads[i]) per += " " + std::to_string(t);
    }
    logf(
        "frame threads: %s: %s; images acquired before the frame's xrBeginFrame %llu, after it %llu; most images of "
        "one chain held at once %u; xrBeginFrame and xrEndFrame %s ([experiment] frame_threads_log=1)",
        first ? "the first 5 s" : "changed", per.c_str(), static_cast<unsigned long long>(st.before),
        static_cast<unsigned long long>(st.after), st.mostHeld,
        st.oneThread ? "on one thread every frame" : "NOT always on one thread");
    ++st.lines;
}

}  // namespace

void frame_threads_set(bool want) {
    if (on.exchange(want) != want && want) log_line("frame threads: logged ([experiment] frame_threads_log=1)");
}
bool frame_threads_on() {
    return on.load(std::memory_order_relaxed);
}
void frame_threads_note(FrameCall call, XrSwapchain chain) {
    if (!on.load(std::memory_order_relaxed)) return;
    const DWORD tid = GetCurrentThreadId();
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> guard(st.lock);
    st.threads[static_cast<int>(call)].insert(tid);
    switch (call) {
        case FrameCall::kBegin:
            st.begun = true, st.beginThread = tid;
            break;
        case FrameCall::kEnd:
            if (st.begun && st.beginThread != tid) st.oneThread = false;
            st.begun = false;
            break;
        case FrameCall::kAcquire: {
            (st.begun ? st.after : st.before) += 1;
            const uint32_t n = ++st.held[chain];
            st.mostHeld = std::max(st.mostHeld, n);
            break;
        }
        case FrameCall::kRelease:
            if (auto it = st.held.find(chain); it != st.held.end() && it->second) --it->second;
            break;
        default:
            break;
    }
    if (call != FrameCall::kEnd) return;  // (said at a frame's end)
    if (!st.firstMs) st.firstMs = now;
    if (now < st.firstMs + st.summaryAfterMs) return;
    const std::string key = summary_key();
    if (key == st.saidKey || (st.lines && now < st.saidMs + 1000)) return;
    say_summary(st.lines == 0);
    st.saidKey = key, st.saidMs = now;
}
XrResult XRAPI_CALL layerWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info) {
    frame_threads_note(FrameCall::kWaitImage, swapchain);
    return next.WaitSwapchainImage ? next.WaitSwapchainImage(swapchain, info) : XR_ERROR_FUNCTION_UNSUPPORTED;
}
FrameThreadsFacts frame_threads_facts() {
    FrameThreadsFacts f;
    std::lock_guard<std::mutex> guard(st.lock);
    for (int i = 0; i < static_cast<int>(FrameCall::kCount); ++i)
        f.threads[i] = static_cast<uint32_t>(st.threads[i].size());
    f.acquiredBeforeBegin = st.before, f.acquiredAfterBegin = st.after;
    f.mostHeld = st.mostHeld, f.beginEndOneThread = st.oneThread, f.lines = st.lines;
    return f;
}
void frame_threads_reset_for_tests(uint64_t summaryAfterMs) {
    std::lock_guard<std::mutex> guard(st.lock);
    for (auto& t : st.threads) t.clear();
    st.begun = false, st.beginThread = 0, st.before = st.after = 0, st.held.clear(), st.mostHeld = 0;
    st.oneThread = true, st.firstMs = st.saidMs = 0, st.summaryAfterMs = summaryAfterMs, st.saidKey.clear();
    st.lines = 0;
}

}  // namespace simqvfr::layer
