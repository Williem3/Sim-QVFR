// The paced frame generator's place in the calls to the runtime: see hooks.h.
//
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "layer/framegen_paced/hooks.h"

#include <atomic>
#include <cstring>
#include <cwchar>

#include "engine/framegen_wanted.h"
#include "layer/framegen_paced/engine.h"
#include "layer/framegen_warp.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced {

namespace {

Dispatch real;  // the runtime's (the layers below)
PFN_xrDestroyInstance realDestroyInstance = nullptr;
bool wrapped = false;
std::atomic<bool> sessionOurs{false};
bool warps = true;  // the launch's framegen_mode is not copy: the game's mod makes the vectors

// Why layer/framegen.h runs the session, null: this engine may.
const char* refused_before_start(const XrSessionCreateInfo* info) {
    const auto* binding = info ? static_cast<const XrBaseInStructure*>(info->next) : nullptr;
    if (binding && binding->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR)
        return "the game is Direct3D 12, this engine Direct3D 11 only";
    if (!experiment.cpuSettings) return "a baseline or log-only run";
    if (!experiment.views4 || !experiment.views4ComposeD3D11) return "not QVFR composed by the layer on Direct3D 11";
    if (experiment.vectorXrLoaded) return "VectorXR is loaded";
    if (experiment.turbo) return "turbo mode is on";
    return nullptr;
}

XrResult XRAPI_CALL create_session_hook(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    experiment.framegen = true;
    const char* why = refused_before_start(info);
    if (!why && create_session(instance, info, session, why)) {
        experiment.framegen = false;
        sessionOurs = true;
        log_line(
            "framegen: engine paced runs this session, on a Direct3D 11 device and a thread of its own (lines "
            "'framegen paced:'); engine core is off");
        return XR_SUCCESS;
    }
    logf("framegen: engine paced can't run this session (%s): engine core has it", why ? why : "unknown");
    return real.CreateSession(instance, info, session);
}

XrResult XRAPI_CALL destroy_session_hook(XrSession session) {
    if (!owns(session)) return real.DestroySession(session);
    sessionOurs = false;
    session_gone();
    const XrResult r = real.DestroySession(session);
    session_released();
    return r;
}

XrResult XRAPI_CALL destroy_instance_hook(XrInstance instance) {
    sessionOurs = false;
    session_gone();
    const XrResult r = realDestroyInstance(instance);
    session_released();
    return r;
}

XrResult XRAPI_CALL begin_session_hook(XrSession session, const XrSessionBeginInfo* info) {
    const XrResult r = real.BeginSession(session, info);
    if (XR_SUCCEEDED(r)) session_begun(session);
    return r;
}

XrResult XRAPI_CALL end_session_hook(XrSession session) {
    session_ending(session);
    return real.EndSession(session);
}

XrResult XRAPI_CALL wait_frame_hook(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    return owns(session) ? wait_frame(session, state) : real.WaitFrame(session, info, state);
}

XrResult XRAPI_CALL begin_frame_hook(XrSession session, const XrFrameBeginInfo* info) {
    return owns(session) ? begin_frame(session) : real.BeginFrame(session, info);
}

XrResult XRAPI_CALL end_frame_hook(XrSession session, const XrFrameEndInfo* info) {
    return owns(session) ? end_frame(session, info) : real.EndFrame(session, info);
}

XrResult XRAPI_CALL create_swapchain_hook(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    XrResult r = XR_SUCCESS;
    return create_swapchain(session, info, chain, r) ? r : real.CreateSwapchain(session, info, chain);
}

XrResult XRAPI_CALL destroy_swapchain_hook(XrSwapchain chain) {
    XrResult r = XR_SUCCESS;
    return destroy_swapchain(chain, r) ? r : real.DestroySwapchain(chain);
}

XrResult XRAPI_CALL enumerate_images_hook(XrSwapchain chain, uint32_t capacity, uint32_t* count,
                                          XrSwapchainImageBaseHeader* images) {
    XrResult r = XR_SUCCESS;
    return enumerate_images(chain, capacity, count, images, r)
               ? r
               : real.EnumerateSwapchainImages(chain, capacity, count, images);
}

XrResult XRAPI_CALL acquire_image_hook(XrSwapchain chain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
    XrResult r = XR_SUCCESS;
    return acquire_image(chain, index, r) ? r : real.AcquireSwapchainImage(chain, info, index);
}

XrResult XRAPI_CALL wait_image_hook(XrSwapchain chain, const XrSwapchainImageWaitInfo* info) {
    XrResult r = XR_SUCCESS;
    return wait_image(chain, r) ? r : real.WaitSwapchainImage(chain, info);
}

XrResult XRAPI_CALL release_image_hook(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    XrResult r = XR_SUCCESS;
    return release_image(chain, r) ? r : real.ReleaseSwapchainImage(chain, info);
}

XrResult XRAPI_CALL destroy_space_hook(XrSpace space) {
    return destroy_space(space) ? XR_SUCCESS : real.DestroySpace(space);
}

// The game's functions the layer doesn't take itself come from here (layerGetInstanceProcAddr): two of them are ours.
XrResult XRAPI_CALL get_instance_proc_addr_hook(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    const XrResult r = real.GetInstanceProcAddr(instance, name, function);
    if (XR_FAILED(r) || !name || !function || !*function) return r;
    if (std::strcmp(name, "xrWaitSwapchainImage") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&wait_image_hook);
    } else if (std::strcmp(name, "xrDestroyInstance") == 0) {
        realDestroyInstance = reinterpret_cast<PFN_xrDestroyInstance>(*function);
        *function = reinterpret_cast<PFN_xrVoidFunction>(&destroy_instance_hook);
    }
    return r;
}

// Le Mans Ultimate and Assetto Corsa: Direct3D 11, one thread for the game's frame calls and drawing, vectors without the
// head's motion.
bool supported(const games::GameInfo* info) {
    return info && info->id && (std::strcmp(info->id, "lmu") == 0 || std::strcmp(info->id, "ac") == 0);
}

}  // namespace

bool selected(const wchar_t* ini, const games::GameInfo* info) {
    if (!supported(info)) {
        log_line("experiment: framegen engine core (the paced one is for Le Mans Ultimate and Assetto Corsa)");
        return false;
    }
    wchar_t engine[16] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_engine", L"paced", engine, 16, ini);
    const bool core = _wcsicmp(engine, L"core") == 0;
    warps = !framegen_mode_copy(ini);
    logf("experiment: framegen engine %s%s", core ? "core ([experiment] framegen_engine=core)" : "paced",
         core || _wcsicmp(engine, L"paced") == 0 ? "" : " (framegen_engine is neither core nor paced: the default)");
    return !core;
}

void wrap_dispatch(Dispatch& d, const LiveSettings& settings) {
    real = d;
    wrapped = true;
    live(settings);
    set_api({d.WaitFrame, d.BeginFrame, d.EndFrame, d.EnumerateSwapchainImages, d.AcquireSwapchainImage,
             d.WaitSwapchainImage, d.ReleaseSwapchainImage, d.CreateSession, d.CreateSwapchain, d.DestroySwapchain,
             d.DestroySpace, d.LocateViews});
    d.GetInstanceProcAddr = get_instance_proc_addr_hook;
    d.CreateSession = create_session_hook;
    d.DestroySession = destroy_session_hook;
    d.BeginSession = begin_session_hook;
    d.EndSession = end_session_hook;
    d.WaitFrame = wait_frame_hook;
    d.BeginFrame = begin_frame_hook;
    d.EndFrame = end_frame_hook;
    d.CreateSwapchain = create_swapchain_hook;
    d.DestroySwapchain = destroy_swapchain_hook;
    d.EnumerateSwapchainImages = enumerate_images_hook;
    d.AcquireSwapchainImage = acquire_image_hook;
    d.WaitSwapchainImage = wait_image_hook;
    d.ReleaseSwapchainImage = release_image_hook;
    d.DestroySpace = destroy_space_hook;
}

void live(const LiveSettings& settings) {
    if (!wrapped) return;
    Settings s;
    s.on = settings.fgOn;
    s.warps = warps && settings.fgMode != static_cast<int>(FramegenMode::Copy);
    s.interpolate = s.warps && settings.fgMode == static_cast<int>(FramegenMode::Interpolate);
    s.automatic = settings.fgAutomatic;
    s.belowPercent = settings.fgAutoBelow;
    s.headroomPercent = settings.fgAutoHeadroom;
    set_settings(s);
}

bool has_session() {
    return sessionOurs;
}

double refresh_hz() {
    double generatedGpuMs = 0, refreshMs = 0;
    timings(generatedGpuMs, refreshMs);
    return refreshMs > 0 ? 1000.0 / refreshMs : 0.0;
}

bool osd(double& realFps, double& totalFps, double& generatedGpuMs, double& refreshMs) {
    static uint64_t lastGame = 0, lastShown = 0;
    static LARGE_INTEGER lastAt{};
    if (!wrapped || frames_per_game_frame() != 2) return false;
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    uint64_t frames = 0, shown = 0;
    totals(frames, shown);
    const double seconds =
        static_cast<double>(now.QuadPart - lastAt.QuadPart) / static_cast<double>(frequency.QuadPart);
    const uint64_t games = frames - lastGame, showns = shown - lastShown;
    lastGame = frames, lastShown = shown, lastAt = now;
    if (seconds <= 0.05 || seconds > 10) return false;
    realFps = static_cast<double>(games) / seconds;
    totalFps = static_cast<double>(showns) / seconds;
    timings(generatedGpuMs, refreshMs);
    return true;
}

}  // namespace simqvfr::layer::framegen_paced
