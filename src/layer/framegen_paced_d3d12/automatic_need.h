// The D3D12 paced frame generator's Automatic: a game frame's CPU need from the game's frame calls, by the threads it
// makes them on. Our own holds are taken off where they fall: xrWaitFrame's (the pace), xrBeginFrame's and
// xrWaitSwapchainImage's (a stand-in not free yet), and the engine's lock in each.
// - One thread: the frame's interval (xrEndFrame to xrEndFrame) less every hold since the last xrEndFrame.
// - Split threads (AC EVO waits on its game thread, renders on another): the largest of
//   - the waiting thread's own CPU time between its xrWaitFrame's return and its next call (its cycle count; where that
//     can't be turned into time, its wall time there),
//   - the rendering thread's own time, from its xrBeginFrame's call to its xrEndFrame less our holds in between,
//   - the interval less the larger of the two threads' holds: a waiting thread that is never held in xrWaitFrame may
//     still be gated by our hold on the rendering thread (it waits for that thread in its own code), and its wall time
//     would then count our hold as its work. The two holds overlap in time: never their sum.
//   Nothing known (a thread just changed): the whole interval, so 2x stays.
// Plain arithmetic (tests/framegen_paced_d3d12_test.cpp).
#pragma once

#include <algorithm>
#include <cstdint>

namespace simqvfr::layer::framegen_paced_d3d12 {

struct FrameCalls {
    int64_t intervalNs = 0;    // xrEndFrame to xrEndFrame
    bool split = false;        // the frame waited for on another thread than the one that ends it
    int64_t heldNs = 0;        // one thread: every hold of ours since the last xrEndFrame
    int64_t waitCpuNs = -1;  // split: the waiting thread's CPU time between its last return and its call (-1 not known)
    int64_t waitWorkNs = -1;   // ... its wall time there (-1 not known): only where its CPU time isn't known
    int64_t waitHoldNs = -1;   // ... its last xrWaitFrame's hold, our lock's wait in it too (-1 not known)
    int64_t renderNs = -1;     // split: the ending thread from its xrBeginFrame's call to its xrEndFrame (-1 not known)
    int64_t renderHeldNs = 0;  // ... our holds in that span (the lock's wait, xrBeginFrame's, xrWaitSwapchainImage's)
};

// The rendering thread's own time in its span (-1 not known).
inline int64_t render_own(const FrameCalls& f) {
    return f.renderNs >= 0 ? std::max<int64_t>(0, f.renderNs - f.renderHeldNs) : -1;
}
// The interval less the larger of the two threads' holds (-1 not known).
inline int64_t gated_by_holds(const FrameCalls& f) {
    if (f.waitHoldNs < 0 && f.renderNs < 0) return -1;
    return std::max<int64_t>(0, f.intervalNs - std::max(f.waitHoldNs, f.renderNs >= 0 ? f.renderHeldNs : 0));
}

inline int64_t cpu_need(const FrameCalls& f) {
    if (!f.split) return std::max<int64_t>(0, f.intervalNs - f.heldNs);
    const int64_t wait = f.waitCpuNs >= 0 ? f.waitCpuNs : f.waitWorkNs;
    const int64_t need = std::max({wait, render_own(f), gated_by_holds(f)});
    return need >= 0 ? need : f.intervalNs;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
