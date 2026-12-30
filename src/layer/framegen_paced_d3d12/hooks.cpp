// The D3D12 paced frame generator's place in the calls to the runtime: see hooks.h.
//
// PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "layer/framegen_paced_d3d12/frame_trace.h"
#include "layer/framegen_paced_d3d12/hooks.h"

#include <atomic>
#include <cstring>
#include <cwchar>

#include "engine/framegen_wanted.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/picture.h"
#include "layer/framegen_warp.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

Dispatch real;  // the runtime's (the layers below)
PFN_xrDestroyInstance realDestroyInstance = nullptr;
bool wrapped = false;
std::atomic<bool> sessionOurs{false};
PictureSettings pictureStart;  // the launch's framegen_paced_picture (warps: paced) and framegen_paced_dump
bool traceStart = false;       // the launch's framegen_paced_trace

// Why layer/framegen.h runs the session, null: this engine may.
const char* refused_before_start(const XrSessionCreateInfo* info) {
    const auto* binding = info ? static_cast<const XrBaseInStructure*>(info->next) : nullptr;
    if (!binding || binding->type != XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) return "the game is not Direct3D 12";
    if (!experiment.cpuSettings) return "a baseline or log-only run";
    // Composed by the layer (four views, or the replay): what the headset is shown is then the layer's own output
    // swapchains, acquired by its compositor after the game's xrBeginFrame, where the engine's hold for a free stand-in
    // has run (engine.cpp begin_frame). A game's own eye swapchains may be acquired before xrBeginFrame (not known for
    // AC Evo), which only the slower fallback in xrWaitSwapchainImage covers.
    if (!experiment.views4Compose && !experiment.replayCompose) return "not QVFR composed by the layer on Direct3D 12";
    if (experiment.vectorXrLoaded) return "VectorXR is loaded";
    if (experiment.turbo) return "turbo mode is on";
    return nullptr;
}

XrResult XRAPI_CALL create_session_hook(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    experiment.framegen = true;
    const char* why = refused_before_start(info);
    if (!why && create_session(instance, info->systemId, info, session, why)) {
        experiment.framegen = false;
        sessionOurs = true;
        log_line(
            "framegen: engine paced d3d12 runs this session, on a queue and a thread of its own (lines 'framegen paced "
            "d3d12:'); engine core is off");
        return XR_SUCCESS;
    }
    if (why && std::strcmp(why, "not enough graphics memory") == 0) {
        experiment.framegen = false;
        log_line(
            "framegen: off for this session: not enough graphics memory for frame generation (the density stays as it "
            "is)");
    } else {
        logf("framegen: engine paced d3d12 can't run this session (%s): engine core has it", why ? why : "unknown");
    }
    return real.CreateSession(instance, info, session);
}

XrResult XRAPI_CALL destroy_session_hook(XrSession session) {
    if (!owns(session)) return real.DestroySession(session);
    sessionOurs = false;
    if (session_gone()) {  // (the card still writes into the runtime's images: destroying them would be a use after free)
        log_line(
            "framegen paced d3d12: the runtime's session kept, not destroyed: our queue still writes into its "
            "swapchains' images");
        session_released();
        return XR_SUCCESS;
    }
    const XrResult r = real.DestroySession(session);
    session_released();
    return r;
}

XrResult XRAPI_CALL destroy_instance_hook(XrInstance instance) {
    sessionOurs = false;
    // As at xrDestroySession: the instance would take the session with it, also one kept at an earlier
    // xrDestroySession (g.s gone by then: the flag stays).
    if (session_gone() || runtime_session_kept()) {
        log_line(
            "framegen paced d3d12: the runtime's instance kept, not destroyed: our queue still writes into its "
            "session's swapchain images");
        session_released();
        return XR_SUCCESS;
    }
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
    return wait_image(chain, info ? info->timeout : XR_INFINITE_DURATION, r) ? r : real.WaitSwapchainImage(chain, info);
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

}  // namespace

bool selected(const wchar_t* ini, const games::GameAdapter* adapter) {
    const bool asked = adapter && adapter->framegen_paced_d3d12();
    wchar_t engine[16] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_engine_d3d12", L"core", engine, 16, ini);
    const bool paced = _wcsicmp(engine, L"paced") == 0 || faults().selectIgnoresKey;
    if (!asked) return false;  // every game that didn't ask: nothing of this engine, nothing logged
    if (!paced) {
        logf("experiment: framegen engine d3d12 core%s (the paced one with [experiment] framegen_engine_d3d12=paced)",
             _wcsicmp(engine, L"core") == 0 ? "" : " (framegen_engine_d3d12 is neither core nor paced: the default)");
        return false;
    }
    wchar_t picture[16] = {};
    // The moved picture by default; copy (each frame twice) on request.
    GetPrivateProfileStringW(L"experiment", L"framegen_paced_picture", L"paced", picture, 16, ini);
    const bool copies = _wcsicmp(picture, L"copy") == 0;
    logf("experiment: framegen engine d3d12 paced, its picture: %s",
         copies ? "copy (each frame twice; framegen_paced_picture=copy)"
         : _wcsicmp(picture, L"paced") == 0
             ? "paced (the warp of the game's vectors)"
             : "paced (the warp of the game's vectors; framegen_paced_picture is neither "
               "copy nor paced: the default)");
    return true;
}

bool wrap_if_selected(Dispatch& d, const wchar_t* ini, const games::GameAdapter* adapter,
                      const LiveSettings& settings) {
    if (!selected(ini, adapter)) return false;
    pictureStart = picture_settings_of(ini, static_cast<int>(FramegenMode::Extrapolate));
    set_copy_at_launch(framegen_mode_copy(ini));  // (the mod then makes no vectors this launch)
    traceStart = GetPrivateProfileIntW(L"experiment", L"framegen_paced_trace", 0, ini) != 0;
    trace::set_launch_value((int)GetPrivateProfileIntW(L"experiment", L"framegen_paced_d3d12_frame_trace", 0, ini));
    wrap_dispatch(d, settings);
    return true;
}

void wrap_dispatch(Dispatch& d, const LiveSettings& settings) {
    real = d;
    wrapped = true;
    live(settings);
    set_api({d.WaitFrame, d.BeginFrame, d.EndFrame, d.EnumerateSwapchainImages, d.AcquireSwapchainImage,
             d.WaitSwapchainImage, d.ReleaseSwapchainImage, d.CreateSession, d.CreateSwapchain, d.DestroySwapchain,
             d.DestroySpace, d.EnumerateViewConfigurationViews, d.LocateViews});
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
    s.trace = traceStart;
    s.automatic = settings.fgAutomatic;
    s.belowPercent = settings.fgAutoBelow;
    s.headroomPercent = settings.fgAutoHeadroom;
    set_settings(s);
    // The picture: the launch's choice, the mode live (framegen_mode=copy: each frame twice even when paced).
    PictureSettings p = pictureStart;
    p.warps = pictureStart.warps && settings.fgMode != static_cast<int>(FramegenMode::Copy);
    p.interpolate = p.warps && settings.fgMode == static_cast<int>(FramegenMode::Interpolate);
    p.thin = settings.fgPacedThin;
    p.reactive = settings.fgPacedReactive;
    p.fromBefore = settings.fgPacedFromBefore;
    p.dark = settings.fgPacedDark;
    p.dumpFrame = settings.fgPacedDump;
    p.dumpCount = settings.fgPacedDumpCount;
    set_picture_settings(p);
    trace::live(settings.fgPacedFrameTrace);
}

bool moves_pictures() {
    return wrapped && pictureStart.warps;
}

bool has_session() {
    return sessionOurs;
}

double refresh_hz() {
    const double ms = refresh_ms();
    return ms > 0 ? 1000.0 / ms : 0.0;
}

bool osd(double& realFps, double& totalFps, double& refreshMs) {
    static uint64_t lastGame = 0, lastPictures = 0;
    static LARGE_INTEGER lastAt{};
    if (!wrapped || frames_per_game_frame() != 2) return false;
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    uint64_t frames = 0, shown = 0;
    totals(frames, shown);
    const uint64_t pictures = pictures_shown();
    const double seconds =
        static_cast<double>(now.QuadPart - lastAt.QuadPart) / static_cast<double>(frequency.QuadPart);
    const uint64_t games = frames - lastGame, made = pictures - lastPictures;
    lastGame = frames, lastPictures = pictures, lastAt = now;
    if (seconds <= 0.05 || seconds > 10) return false;
    realFps = static_cast<double>(games) / seconds;
    // What the headset got as new pictures: the game's frames and the generated ones; a repeat (a copy) is not one.
    totalFps = faults().osdCountsRepeats ? 2 * realFps : static_cast<double>(made) / seconds;
    refreshMs = refresh_ms();
    return true;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
