// The layer's marks around its calls into the OpenXR runtime (src/layer/runtime_mark.cpp) against a fake runtime: each
// wrapped call sees one mark on its thread while it runs (two when one calls another), none after; the entries the
// runtime didn't give stay null; every call reaches the fake once, in order. Control: the same fake unwrapped sees
// no mark.
#include <string>
#include <vector>

#include "engine/periphery_mip.h"
#include "layer/layer.h"
#include "test_util.h"

namespace simqvfr::layer {
void runtime_mark_wrap_dispatch(Dispatch& d);  // (runtime_mark.cpp)
}

namespace {

namespace layer = simqvfr::layer;
namespace mv12 = simqvfr::mv12;

std::vector<std::string> calls;
std::vector<int> depths;
layer::Dispatch* wrapped = nullptr;

XrResult XRAPI_CALL fake_release(XrSwapchain, const XrSwapchainImageReleaseInfo*) {
    calls.push_back("release");
    depths.push_back(mv12::runtime_call_depth());
    return XR_SUCCESS;
}
// (as a runtime's xrEndFrame that releases an image of its own through the same table)
XrResult XRAPI_CALL fake_end(XrSession, const XrFrameEndInfo*) {
    calls.push_back("end");
    depths.push_back(mv12::runtime_call_depth());
    if (wrapped && wrapped->ReleaseSwapchainImage) wrapped->ReleaseSwapchainImage(XR_NULL_HANDLE, nullptr);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL fake_wait(XrSwapchain, const XrSwapchainImageWaitInfo*) {
    calls.push_back("wait");
    depths.push_back(mv12::runtime_call_depth());
    return XR_TIMEOUT_EXPIRED;  // (the runtime's own result handed back as it is)
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    layer::Dispatch d;
    d.EndFrame = fake_end;
    d.ReleaseSwapchainImage = fake_release;
    d.WaitSwapchainImage = fake_wait;
    // Control: unwrapped, no mark inside.
    wrapped = &d;
    d.EndFrame(XR_NULL_HANDLE, nullptr);
    const bool controlUnmarked = depths.size() == 2 && depths[0] == 0 && depths[1] == 0;
    const int c0 = depths.size() > 0 ? depths[0] : -1, c1 = depths.size() > 1 ? depths[1] : -1;
    calls.clear(), depths.clear();
    layer::Dispatch m = d;
    layer::runtime_mark_wrap_dispatch(m);
    wrapped = &m;
    const bool nullsKept = m.AcquireSwapchainImage == nullptr && m.CreateSession == nullptr && m.BeginFrame == nullptr;
    const bool replaced = m.EndFrame != d.EndFrame && m.ReleaseSwapchainImage != d.ReleaseSwapchainImage &&
                          m.WaitSwapchainImage != d.WaitSwapchainImage;
    const XrResult endResult = m.EndFrame(XR_NULL_HANDLE, nullptr);
    const int after = mv12::runtime_call_depth();
    const XrResult waitResult = m.WaitSwapchainImage(XR_NULL_HANDLE, nullptr);
    const int afterWait = mv12::runtime_call_depth();
    const bool order = calls == std::vector<std::string>{"end", "release", "wait"};
    const bool marked = depths == std::vector<int>{1, 2, 1} && after == 0 && afterWait == 0;
    const bool results = endResult == XR_SUCCESS && waitResult == XR_TIMEOUT_EXPIRED;
    mv12::runtime_call(false);  // (an unbalanced leave never goes below none)
    const bool floor = mv12::runtime_call_depth() == 0;
    const bool ok = nullsKept && replaced && order && marked && results && floor;
    std::printf(
        "runtime mark gate wrap: nulls kept=%d, entries replaced=%d, order end-release-wait=%d, marks inside %d,%d,%d "
        "and after %d,%d, results kept=%d, floor=%d -> %s\n",
        nullsKept ? 1 : 0, replaced ? 1 : 0, order ? 1 : 0, depths.size() > 0 ? depths[0] : -1,
        depths.size() > 1 ? depths[1] : -1, depths.size() > 2 ? depths[2] : -1, after, afterWait, results ? 1 : 0,
        floor ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "runtime mark: each wrapped call runs marked (nested calls twice), unmarked after, nulls stay null");
    std::printf("runtime mark gate wrap control: unwrapped, marks inside %d,%d -> %s\n", c0, c1,
                controlUnmarked ? "FAIL as it must" : "CHECK");
    check(controlUnmarked, "runtime mark: the control: the fake unwrapped sees no mark");
    return test_result();
}
