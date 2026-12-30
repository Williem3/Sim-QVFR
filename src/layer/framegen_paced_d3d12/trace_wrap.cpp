// The frame trace without the paced engine (framegen_paced_d3d12_frame_trace not 0 at the launch): a baseline launch
// (framegen=0, qvfr_off_test=1) or a session the engine refused. Above the engine's calls, every call passed on with the
// same arguments, its result returned as it is. A session the engine runs is the engine's (it traces it itself); a
// D3D12 session it doesn't run is traced here: our xrWaitFrame, xrBeginFrame and xrEndFrame points, the game's
// submissions (frame_trace.cpp's hooks) and at the game's xrEndFrame one Signal of a fence of the trace's on the
// binding's queue, after the game's own submissions of that frame (its GPU end). A failure of the trace's (no fence,
// a Signal refused) turns it off for the session with one line; the calls go on.
#include <d3d12.h>

#include <atomic>
#include <mutex>

#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/frame_trace.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12::trace {
namespace {

Dispatch next;                                  // the calls below: the engine's or the runtime's
std::atomic<XrSession> traced{XR_NULL_HANDLE};  // the session traced here
std::mutex endM;                                // the fence and queue below: xrEndFrame against xrDestroySession
Microsoft::WRL::ComPtr<ID3D12Fence> endFence;   // (the traced session's)
Microsoft::WRL::ComPtr<ID3D12CommandQueue> endQueue;  // (a reference of ours: the game may let its own go first)
std::atomic<uint64_t> endValue{0};
std::atomic<bool> failed{false};

bool ours(XrSession s) {
    return s != XR_NULL_HANDLE && s == traced.load() && !failed.load();
}

XrResult XRAPI_CALL create_session_hook(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    const XrResult r = next.CreateSession(instance, info, session);
    if (XR_FAILED(r) || !session || owns(*session)) return r;  // (the engine's: it traces it)
    const auto* b = info ? static_cast<const XrBaseInStructure*>(info->next) : nullptr;
    if (!b || b->type != XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) return r;
    const auto* d12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(b);
    Microsoft::WRL::ComPtr<ID3D12Fence> f;
    if (!d12->device || !d12->queue || FAILED(d12->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
        log_line("framegen paced d3d12: frame trace: off for this session (no fence of its own for the game's frames)");
        return r;
    }
    {
        std::lock_guard lock(endM);
        endFence = f;
        endQueue = d12->queue;
    }
    endValue = 0;
    failed = false;
    traced = *session;
    start(d12->device, d12->queue, nullptr);
    set_passed_through(true);
    log_line(
        "framegen paced d3d12: frame trace: this session is the game's own (the paced engine doesn't run it): traced "
        "on its own calls, one Signal of the trace's at each xrEndFrame on the binding's queue (in the baseline too)");
    return r;
}

XrResult XRAPI_CALL destroy_session_hook(XrSession session) {
    const bool was = session != XR_NULL_HANDLE && session == traced.load();
    if (was) {
        traced = XR_NULL_HANDLE;
        stop();
        {
            std::lock_guard lock(endM);
            endFence.Reset();
            endQueue.Reset();
        }
        set_passed_through(false);
    }
    return next.DestroySession(session);
}

XrResult XRAPI_CALL end_session_hook(XrSession session) {
    if (ours(session)) session_ended();
    return next.EndSession(session);
}

XrResult XRAPI_CALL wait_frame_hook(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    const bool on = ours(session);
    if (on) wait_call();
    const XrResult r = next.WaitFrame(session, info, state);
    if (on) wait_return();
    return r;
}

XrResult XRAPI_CALL begin_frame_hook(XrSession session, const XrFrameBeginInfo* info) {
    const bool on = ours(session);
    if (on) begin_call();
    const XrResult r = next.BeginFrame(session, info);
    if (on) begin_return();
    return r;
}

XrResult XRAPI_CALL end_frame_hook(XrSession session, const XrFrameEndInfo* info) {
    const bool on = ours(session);
    if (on) {
        end_call();
        // (after the game's own submissions of this frame: its GPU end)
        const uint64_t v = ++endValue;
        bool signalled = false;
        {
            std::lock_guard lock(endM);
            if (endQueue && endFence && SUCCEEDED(endQueue->Signal(endFence.Get(), v))) {
                end_signal(endFence.Get(), v);
                signalled = true;
            }
        }
        if (!signalled && !failed.exchange(true)) {
            log_line("framegen paced d3d12: frame trace: off for this session (the game's queue refused its Signal)");
        }
    }
    const XrResult r = next.EndFrame(session, info);
    if (on) {
        end_return();  // (the runtime's own work inside its xrEndFrame is not the game's)
        runtime_end_return();
    }
    return r;
}

}  // namespace

void wrap_trace_only(Dispatch& d, const wchar_t* ini) {
    const int value = (int)GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_frame_trace", 0, ini);
    if (value == 0) return;                        // (as today: nothing wrapped)
    if (!launch_value()) set_launch_value(value);  // (the engine's wrap didn't run: framegen=0 at the launch)
    next = d;
    d.CreateSession = create_session_hook;
    d.DestroySession = destroy_session_hook;
    d.EndSession = end_session_hook;
    d.WaitFrame = wait_frame_hook;
    d.BeginFrame = begin_frame_hook;
    d.EndFrame = end_frame_hook;  // (said once a D3D12 session is traced here: nothing for another API's)
}

}  // namespace simqvfr::layer::framegen_paced_d3d12::trace
