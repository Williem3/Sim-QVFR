// [experiment] frame_threads_log (0 by default): the game's threads for its frame and swapchain calls, for the frame
// generator's pacing (frame_threads.cpp). One atomic check a call with it off.
#pragma once

#include <cstdint>

#include "xr.h"

namespace simqvfr::layer {

enum class FrameCall : uint8_t { kWait, kBegin, kEnd, kAcquire, kWaitImage, kRelease, kCount };

void frame_threads_set(bool on);
bool frame_threads_on();
// One of the game's calls on this thread (the swapchain's for the image calls); the summary said from here.
void frame_threads_note(FrameCall call, XrSwapchain chain = XR_NULL_HANDLE);
// The game's xrWaitSwapchainImage (intercepted only with the key on): noted, then the runtime's.
XrResult XRAPI_CALL layerWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info);

// The facts so far (the tests): distinct threads a call kind ran on, acquires before / after the frame's begin,
// the most images of one chain held at once, begin and end on one thread every frame, summary lines said.
struct FrameThreadsFacts {
    uint32_t threads[static_cast<int>(FrameCall::kCount)] = {};
    uint64_t acquiredBeforeBegin = 0, acquiredAfterBegin = 0;
    uint32_t mostHeld = 0;
    bool beginEndOneThread = true;
    uint32_t lines = 0;
};
FrameThreadsFacts frame_threads_facts();
void frame_threads_reset_for_tests(uint64_t summaryAfterMs);

}  // namespace simqvfr::layer
