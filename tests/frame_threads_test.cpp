// [experiment] frame_threads_log (src/layer/frame_threads.cpp): the game's frame and swapchain calls as a game makes
// them, on a fake runtime below the layer's xrWaitSwapchainImage. A game rendering on one thread and waiting on
// another, its images acquired after xrBeginFrame, two held at once: each fact counted, one summary after the delay
// and none more while nothing changes, one when begin and end part threads; the image wait handed to the runtime as
// it is. Control: the key off: nothing counted, no line.
#include <thread>

#include "layer/frame_threads.h"
#include "layer/layer.h"
#include "test_util.h"

namespace {

namespace layer = simqvfr::layer;
using layer::FrameCall;

int waits = 0;
XrResult XRAPI_CALL fake_wait_image(XrSwapchain, const XrSwapchainImageWaitInfo*) {
    ++waits;
    return XR_TIMEOUT_EXPIRED;  // (the runtime's own result handed back as it is)
}

// One frame of a game: xrWaitFrame on `waitOn`'s thread (another thread when given), the rest on this one, two images
// of chain `c` acquired after xrBeginFrame and released before xrEndFrame (`endOther`: xrEndFrame on another thread).
void game_frame(XrSwapchain c, bool waitElsewhere, bool endOther) {
    if (waitElsewhere)
        std::thread([] { layer::frame_threads_note(FrameCall::kWait); }).join();
    else
        layer::frame_threads_note(FrameCall::kWait);
    layer::frame_threads_note(FrameCall::kBegin);
    layer::frame_threads_note(FrameCall::kAcquire, c);
    layer::frame_threads_note(FrameCall::kAcquire, c);
    layer::layerWaitSwapchainImage(c, nullptr);
    layer::frame_threads_note(FrameCall::kRelease, c);
    layer::frame_threads_note(FrameCall::kRelease, c);
    if (endOther)
        std::thread([] { layer::frame_threads_note(FrameCall::kEnd); }).join();
    else
        layer::frame_threads_note(FrameCall::kEnd);
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    layer::next.WaitSwapchainImage = fake_wait_image;
    const XrSwapchain chain = reinterpret_cast<XrSwapchain>(static_cast<uintptr_t>(0x1234));
    // Control: the key off.
    layer::frame_threads_set(false);
    layer::frame_threads_reset_for_tests(0);
    for (int i = 0; i < 4; ++i) game_frame(chain, true, false);
    const layer::FrameThreadsFacts off = layer::frame_threads_facts();
    const bool offNone = off.lines == 0 && off.threads[0] == 0 && off.acquiredAfterBegin == 0 && waits == 4;
    // On: a summary at once (delay 0 for the test), then none while nothing changes.
    layer::frame_threads_set(true);
    layer::frame_threads_reset_for_tests(0);
    for (int i = 0; i < 4; ++i) game_frame(chain, true, false);
    const layer::FrameThreadsFacts on = layer::frame_threads_facts();
    const bool facts = on.threads[static_cast<int>(FrameCall::kWait)] == 4 &&  // (a new thread each frame here)
                       on.threads[static_cast<int>(FrameCall::kBegin)] == 1 &&
                       on.threads[static_cast<int>(FrameCall::kWaitImage)] == 1 && on.acquiredBeforeBegin == 0 &&
                       on.acquiredAfterBegin == 8 && on.mostHeld == 2 && on.beginEndOneThread && on.lines >= 1;
    const uint32_t linesSteady = on.lines;
    // xrEndFrame on another thread: the fact changes (said once its second is up).
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    game_frame(chain, false, true);
    const layer::FrameThreadsFacts parted = layer::frame_threads_facts();
    const bool partedSaid = !parted.beginEndOneThread && parted.lines > linesSteady;
    const bool ok = facts && partedSaid && waits == 9;
    std::printf(
        "frame_threads gate: wait threads %u, begin %u, image wait %u; acquired before begin %llu, after %llu; most "
        "held %u; begin/end one thread %d; lines %u; parted: one thread %d, lines %u; runtime's waits %d -> %s\n",
        on.threads[0], on.threads[1], on.threads[4], static_cast<unsigned long long>(on.acquiredBeforeBegin),
        static_cast<unsigned long long>(on.acquiredAfterBegin), on.mostHeld, on.beginEndOneThread ? 1 : 0, on.lines,
        parted.beginEndOneThread ? 1 : 0, parted.lines, waits, ok ? "PASS" : "CHECK");
    check(ok, "frame threads: each fact counted, a summary once and on a change, the image wait handed down");
    std::printf("frame_threads gate control: the key off, lines %u, threads seen %u -> %s\n", off.lines, off.threads[0],
                offNone ? "FAIL as it must" : "CHECK");
    check(offNone, "frame threads: the control: the key off counts and says nothing");
    layer::frame_threads_set(false);
    return test_result();
}
