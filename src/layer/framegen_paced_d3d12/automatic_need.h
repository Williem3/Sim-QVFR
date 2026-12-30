// The D3D12 paced frame generator's Automatic: a game frame's CPU need from the game's frame calls, by the threads it
// makes them on (the core engine's rule, layer/framegen.h framegen_cpu_need). Our own holds are taken off where they
// fall: xrWaitFrame's (the pace), xrBeginFrame's and xrWaitSwapchainImage's (a stand-in not free yet).
// - One thread: the frame's interval (xrEndFrame to xrEndFrame) less every hold since the last xrEndFrame.
// - Split threads (AC EVO waits on its game thread, renders on another): the larger of the two threads' own work, never
//   one thread's holds off the other's time (they overlap). The waiting thread's: from its last xrWaitFrame's return to
//   its next call. The rendering thread's: from its xrBeginFrame's call to its xrEndFrame, less its holds in between.
//   Neither known (a thread just changed): the whole interval, so 2x stays.
// Plain arithmetic (tests/framegen_paced_d3d12_test.cpp).
#pragma once

#include <algorithm>
#include <cstdint>

namespace simqvfr::layer::framegen_paced_d3d12 {

struct FrameCalls {
    int64_t intervalNs = 0;    // xrEndFrame to xrEndFrame
    bool split = false;        // the frame waited for on another thread than the one that ends it
    int64_t heldNs = 0;        // one thread: every hold of ours since the last xrEndFrame
    int64_t waitWorkNs = -1;   // split: the waiting thread's own work between its last two waits (-1 not known)
    int64_t renderNs = -1;     // split: the ending thread from its xrBeginFrame's call to its xrEndFrame (-1 not known)
    int64_t renderHeldNs = 0;  // ... our holds in that span (xrBeginFrame's, xrWaitSwapchainImage's)
};

inline int64_t cpu_need(const FrameCalls& f) {
    if (!f.split) return std::max<int64_t>(0, f.intervalNs - f.heldNs);
    const int64_t render = f.renderNs >= 0 ? std::max<int64_t>(0, f.renderNs - f.renderHeldNs) : -1;
    const int64_t need = std::max(f.waitWorkNs, render);
    return need >= 0 ? need : f.intervalNs;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
