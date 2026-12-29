// One OpenXR session of the queue probe (probe_session.h).
#include "probe_session.h"

#include "probe_log.h"

#include <string>
#include <thread>

namespace simqvfr::queue_probe {
namespace {

constexpr double kPumpSleepMs = 5;
constexpr double kEndEventsMs = 1000;  // how long to wait for the runtime's EXITING after xrEndSession

// Our first choice of colour format, in order; otherwise the runtime's first.
constexpr DXGI_FORMAT kFormats[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                    DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM};

}  // namespace

const char* state_name(XrSessionState state) {
    switch (state) {
        case XR_SESSION_STATE_IDLE:
            return "IDLE";
        case XR_SESSION_STATE_READY:
            return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED:
            return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE:
            return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED:
            return "FOCUSED";
        case XR_SESSION_STATE_STOPPING:
            return "STOPPING";
        case XR_SESSION_STATE_LOSS_PENDING:
            return "LOSS_PENDING";
        case XR_SESSION_STATE_EXITING:
            return "EXITING";
        default:
            return "UNKNOWN";
    }
}

Session::~Session() {
    destroy();
}

void Session::drain_events(const char* why) {
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xr_.xrPollEvent(xr_.instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
            logf("session: %s: state %s (not this session's)", why,
                 state_name(reinterpret_cast<const XrEventDataSessionStateChanged&>(event).state));
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

XrResult Session::create(ID3D12CommandQueue* queue, const char* queueName) {
    // A runtime may give a new session the old one's handle, so its late events must not be read as this one's.
    drain_events("left over from the session before");
    XrGraphicsBindingD3D12KHR binding = {XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = gpu_.device();
    binding.queue = queue;
    XrSessionCreateInfo info = {XR_TYPE_SESSION_CREATE_INFO};
    info.next = &binding;
    info.systemId = xr_.system;
    const double start = now_ms();
    const XrResult result = xr_.xrCreateSession(xr_.instance, &info, &session_);
    logf("session: xrCreateSession with the %s queue in the binding -> %s (%.1f ms)", queueName,
         xr_.text(result).c_str(), now_ms() - start);
    if (XR_FAILED(result)) {
        session_ = XR_NULL_HANDLE;
        return result;
    }
    // Kept apart from the result above: the binding was taken even when what follows fails.
    XrReferenceSpaceCreateInfo spaceInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    spaceInfo.poseInReferenceSpace.orientation.w = 1;
    const XrResult spaceResult = xr_.xrCreateReferenceSpace(session_, &spaceInfo, &view_);
    if (XR_FAILED(spaceResult)) {
        setupError_ = "xrCreateReferenceSpace(VIEW): " + xr_.text(spaceResult);
        logf("session: %s", setupError_.c_str());
        return result;
    }
    if (make_swapchains()) setUp_ = true;
    return result;
}

bool Session::make_swapchains() {
    uint32_t count = 0;
    xr_.xrEnumerateViewConfigurationViews(xr_.instance, xr_.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                          &count, nullptr);
    std::vector<XrViewConfigurationView> views(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xr_.xrEnumerateViewConfigurationViews(xr_.instance, xr_.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count,
                                          &count, views.data());
    if (count < 2) {
        setupError_ = "the runtime has " + std::to_string(count) + " stereo views";
        logf("session: %s", setupError_.c_str());
        return false;
    }
    xr_.xrEnumerateSwapchainFormats(session_, 0, &count, nullptr);
    std::vector<int64_t> formats(count);
    xr_.xrEnumerateSwapchainFormats(session_, count, &count, formats.data());
    int64_t chosen = formats.empty() ? 0 : formats[0];
    for (DXGI_FORMAT wanted : kFormats) {
        bool found = false;
        for (int64_t format : formats) found = found || format == wanted;
        if (found) {
            chosen = wanted;
            break;
        }
    }
    gpu_.reset_targets();
    for (uint32_t i = 0; i < 2; ++i) {
        Eye& eye = eyes[i];
        XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = chosen;
        info.sampleCount = 1;
        info.width = views[i].recommendedImageRectWidth;
        info.height = views[i].recommendedImageRectHeight;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        const XrResult result = xr_.xrCreateSwapchain(session_, &info, &eye.chain);
        if (XR_FAILED(result)) {
            setupError_ = "xrCreateSwapchain " + std::to_string(info.width) + "x" + std::to_string(info.height) + ": " +
                          xr_.text(result);
            logf("session: %s", setupError_.c_str());
            eye.chain = XR_NULL_HANDLE;
            return false;
        }
        eye.width = info.width;
        eye.height = info.height;
        uint32_t images = 0;
        xr_.xrEnumerateSwapchainImages(eye.chain, 0, &images, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> list(images, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        xr_.xrEnumerateSwapchainImages(eye.chain, images, &images,
                                       reinterpret_cast<XrSwapchainImageBaseHeader*>(list.data()));
        for (const XrSwapchainImageD3D12KHR& image : list) {
            eye.images.push_back(image.texture);
            eye.imageFormat = image.texture->GetDesc().Format;
        }
        eye.drawFormat = typed_format(static_cast<DXGI_FORMAT>(chosen));
        for (ID3D12Resource* image : eye.images) eye.targets.push_back(gpu_.make_target(image, eye.drawFormat));
        logf("session: eye %u swapchain %ux%u, format %lld (images are format %d), %u images", i, eye.width, eye.height,
             static_cast<long long>(chosen), static_cast<int>(eye.imageFormat), images);
    }
    return true;
}

void Session::pump() {
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xr_.xrPollEvent(xr_.instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& changed = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            if (changed.session == session_) {
                state_ = changed.state;
                logf("session: state %s", state_name(changed.state));
                if (changed.state == XR_SESSION_STATE_LOSS_PENDING || changed.state == XR_SESSION_STATE_EXITING)
                    lost_ = true;
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            logf("session: the runtime is going away (instance loss pending)");
            lost_ = true;
        } else if (event.type == XR_TYPE_EVENT_DATA_EVENTS_LOST) {
            logf("session: the runtime dropped events");
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

bool Session::begin(double timeoutMs) {
    const double start = now_ms();
    while (state_ != XR_SESSION_STATE_READY) {
        pump();
        if (lost_) {
            logf("session: the runtime ended the session before it was ready (state %s)", state_name(state_));
            return false;
        }
        if (now_ms() - start > timeoutMs) {
            logf("session: the runtime did not get the session ready in %.0f ms (state %s). Is the headset on?",
                 timeoutMs, state_name(state_));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(kPumpSleepMs)));
    }
    XrSessionBeginInfo info = {XR_TYPE_SESSION_BEGIN_INFO};
    info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    const XrResult result = xr_.xrBeginSession(session_, &info);
    logf("session: xrBeginSession -> %s", xr_.text(result).c_str());
    begun_ = XR_SUCCEEDED(result);
    return begun_;
}

void Session::request_exit() {
    if (session_ == XR_NULL_HANDLE || !begun_) return;
    const XrResult result = xr_.xrRequestExitSession(session_);
    logf("session: xrRequestExitSession -> %s", xr_.text(result).c_str());
}

void Session::end() {
    if (!begun_ || ended_) return;
    ended_ = true;
    const XrResult result = xr_.xrEndSession(session_);
    logf("session: xrEndSession -> %s", xr_.text(result).c_str());
    const double start = now_ms();
    while (XR_SUCCEEDED(result) && !lost_ && now_ms() - start < kEndEventsMs) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(kPumpSleepMs)));
    }
}

void Session::destroy() {
    if (session_ == XR_NULL_HANDLE) return;
    if (abandoned_) {
        logf("session: not destroyed: a thread of ours is still inside the runtime");
        return;
    }
    // The GPU may still copy into or draw on a runtime image.
    gpu_.game().drain();
    gpu_.own().drain();
    end();
    for (Eye& eye : eyes) {
        if (eye.chain != XR_NULL_HANDLE) xr_.xrDestroySwapchain(eye.chain);
        eye = Eye{};
    }
    if (view_ != XR_NULL_HANDLE) xr_.xrDestroySpace(view_);
    view_ = XR_NULL_HANDLE;
    const XrResult result = xr_.xrDestroySession(session_);
    logf("session: xrDestroySession -> %s", xr_.text(result).c_str());
    session_ = XR_NULL_HANDLE;
}

}  // namespace simqvfr::queue_probe
