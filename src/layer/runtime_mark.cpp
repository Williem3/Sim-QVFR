// The layer's calls into the OpenXR runtime marked on the calling thread (mv12::runtime_call): D3D12 work recorded on
// that thread inside such a call, and lists made inside one, are the runtime's (or the layer's own below it), never
// the game's. Work a runtime records on a thread of its own outside these calls carries no mark.
// The paced frame generators' presenter threads call the runtime past these marks (their wrap_dispatch is set below
// them). The D3D12 one does it inside mv12::OwnScope, each call marked by mv12::PresenterRuntimeCall: its work and the
// runtime's there are never the game's, and a list the runtime makes inside such a call is kept as the runtime's
// (live_mirror_list_made) for when another thread records it later.
#include "layer/layer.h"
#include "engine/periphery_mip.h"

namespace simqvfr::layer {

namespace {

Dispatch runtimeBelow;  // (the calls as they were before the marks)

struct Marked {
    Marked() { mv12::runtime_call(true); }
    ~Marked() { mv12::runtime_call(false); }
    Marked(const Marked&) = delete;
    Marked& operator=(const Marked&) = delete;
};

template <typename F, F Dispatch::* M>
struct Mark;
template <typename... A, XrResult (XRAPI_PTR* Dispatch::*M)(A...)>
struct Mark<XrResult(XRAPI_PTR*)(A...), M> {
    static XrResult XRAPI_CALL call(A... a) {
        const Marked mark;
        return (runtimeBelow.*M)(a...);
    }
};

}  // namespace

// The calls below this layer that touch the game's device or its swapchain images wrapped with the mark.
void runtime_mark_wrap_dispatch(Dispatch& d) {
    runtimeBelow = d;
#define SIMQVFR_MARK(name) \
    if (d.name) d.name = Mark<decltype(d.name), &Dispatch::name>::call;
    SIMQVFR_MARK(CreateSession)
    SIMQVFR_MARK(DestroySession)
    SIMQVFR_MARK(BeginSession)
    SIMQVFR_MARK(EndSession)
    SIMQVFR_MARK(WaitFrame)
    SIMQVFR_MARK(BeginFrame)
    SIMQVFR_MARK(EndFrame)
    SIMQVFR_MARK(CreateSwapchain)
    SIMQVFR_MARK(DestroySwapchain)
    SIMQVFR_MARK(EnumerateSwapchainImages)
    SIMQVFR_MARK(AcquireSwapchainImage)
    SIMQVFR_MARK(WaitSwapchainImage)
    SIMQVFR_MARK(ReleaseSwapchainImage)
#undef SIMQVFR_MARK
}

}  // namespace simqvfr::layer
