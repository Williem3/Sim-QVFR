// The session hooks: view configuration, create, destroy, begin, wait and begin frame, and the swapchain
// create, enumerate and acquire hooks.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <dxgi1_4.h>

#include "engine/d3d12_multiview.h"
#include "engine/texture_widen.h"
#include "engine/upscale_service.h"
#include "engine/vectors_service.h"
#include "games/qvfr_off.h"
#include "log.h"
#include "probe/cpu_load.h"
#include "probe/cpu_placement.h"
#include "probe/cpu_isolation.h"
#include "probe/d3d11_capture.h"
#include "probe/d3d11_compose_timer.h"
#include "probe/d3d12_trace.h"
#include "probe/dred.h"
#include "probe/gpu_frame_timer.h"
#include "probe/gpu_load.h"
#include "probe/hang_watch.h"
#include "probe/pass_census.h"
#include "probe/vram_census.h"
#include "quad/output_density.h"
#include "quad/session_graphics.h"
#include "xr.h"
#include "layer/frame_latency.h"
#include "layer/framegen_paced/hooks.h"
#include "layer/framegen_paced_d3d12/hooks.h"
#include "layer/xr_clock.h"
#include "layer/layer.h"
#include "layer/frame_threads.h"
#include "layer/mirror.h"
#include "layer/report_queue.h"
#include "layer/turbo.h"

namespace simqvfr::layer {

FocusImagesStart focus_images_start(ID3D12Device* device, ID3D12CommandQueue* queue) {
    FocusImagesStart s;
    s.device = device;
    s.queue = queue;
    s.ini = live.ini.c_str();
    s.mode = experiment.replayProbe;
    s.compose = experiment.replayCompose;
    s.apiPath = experiment.apiPath;
    s.post = experiment.replayPost;
    s.dlss = experiment.replayDlss;
    s.dlssScale = experiment.replayDlssFocusScale / 100.0;
    s.boxFraction = experiment.replayFocusPercent / 100.0;
    s.pixelScale = experiment.replayFocusScalePercent / 100.0;
    if (experiment.replayCompose) {
        // The API path takes [quad]'s sizes: the box a share of the (cropped) view the game renders, the focus views
        // focus_percent x focus_density of the native eye wide, against the game's eye at periphery_scale.
        const double box = std::clamp(experiment.box_x(), 0.05, 0.6);
        const double eye = experiment.eyeScale * experiment.eyeShapeW * experiment.crop().kept_width();
        const double k = eye > 0 ? experiment.views4Layout.focus / eye : box * 2;
        s.boxFraction = box;
        s.pixelScale = std::clamp(k / box, 0.5, 12.0);
        // The same vertically: a crop keeps different shares of the eye's width and height, and the focus height may be
        // set on its own.
        const double boxY = std::clamp(experiment.box_y(), 0.05, 0.6);
        const double eyeY = experiment.eyeScale * experiment.eyeShapeH * experiment.crop().kept_height();
        const double kY = eyeY > 0 ? experiment.views4Layout.focusHeight / eyeY : boxY * 2;
        s.boxFractionY = boxY;
        s.pixelScaleY = std::clamp(kY / boxY, 0.5, 12.0);
        if (device) {  // the session's start: for the live sizes (live_ini)
            experiment.replayEyeShareX = eye;
            experiment.replayEyeShareY = eyeY;
        }
    }
    return s;
}

namespace {

int64_t qpc_ns() {
    static const double nsPerTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e9 / static_cast<double>(f.QuadPart);
    }();
    return static_cast<int64_t>(static_cast<double>(qpc_now()) * nsPerTick);
}

TurboWait turboWait(qpc_ns);

}  // namespace

// The runtime's largest swapchain image (XrSystemGraphicsProperties), 0 x 0 when it doesn't say: the limit for an image
// holding both eyes side by side. maxImageRectWidth/Height are a limit per projection view (quad/output_density.h).
static void runtime_swapchain_max(XrInstance instance, XrSystemId system, uint32_t& width, uint32_t& height) {
    width = height = 0;
    PFN_xrVoidFunction function = nullptr;
    if (!next.GetInstanceProcAddr ||
        XR_FAILED(next.GetInstanceProcAddr(instance, "xrGetSystemProperties", &function)) || !function)
        return;
    XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_FAILED(reinterpret_cast<PFN_xrGetSystemProperties>(function)(instance, system, &properties))) return;
    width = properties.graphicsProperties.maxSwapchainImageWidth;
    height = properties.graphicsProperties.maxSwapchainImageHeight;
}

// The runtime's name (xrGetInstanceProperties), "" when it doesn't say.
static std::string runtime_name(XrInstance instance) {
    XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
    PFN_xrVoidFunction function = nullptr;
    const bool known = next.GetInstanceProcAddr &&
                       XR_SUCCEEDED(next.GetInstanceProcAddr(instance, "xrGetInstanceProperties", &function)) &&
                       function &&
                       XR_SUCCEEDED(reinterpret_cast<PFN_xrGetInstanceProperties>(function)(instance, &properties));
    return known ? properties.runtimeName : "";
}

void qvfr_refused_at_start() {
    experiment.views4 = false;  // no doubled eye width or rect rewrite without the engine side
    experiment.qvfrOffAtStart = true;
    if (!games::qvfr_off_reported())  // (the game's start said why itself)
        games::qvfr_off(games::QvfrOffReason::GameBuild, "the game's QVFR start refused this build");
}

XrResult XRAPI_CALL layerEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system,
                                                         XrViewConfigurationType type, uint32_t capacity,
                                                         uint32_t* countOutput, XrViewConfigurationView* views) {
    XrResult r = next.EnumerateViewConfigurationViews(instance, system, type, capacity, countOutput, views);
    const bool stereo = XR_SUCCEEDED(r) && views && countOutput && *countOutput > 0 && capacity > 0 &&
                        type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    uint32_t maxSwapW = 0, maxSwapH = 0;
    if (stereo) runtime_swapchain_max(instance, system, maxSwapW, maxSwapH);
    // The runtime's own eye sizes, before any scaling: with an uneven IPD (Pimax) they differ in width.
    const bool twoEyes = stereo && *countOutput >= 2 && capacity >= 2;
    const OfferSize native0{stereo ? views[0].recommendedImageRectWidth : 0,
                            stereo ? views[0].recommendedImageRectHeight : 0};
    const OfferSize native1 =
        twoEyes ? OfferSize{views[1].recommendedImageRectWidth, views[1].recommendedImageRectHeight} : native0;
    const bool unevenEyes = native0.w != native1.w || native0.h != native1.h;
    if (twoEyes)
        logf("views: the runtime's native eye sizes: view 0 %ux%u, view 1 %ux%u%s", native0.w, native0.h, native1.w,
             native1.h, unevenEyes ? " (they differ)" : "");
    if (stereo) {
        std::lock_guard guard(quad.mutex);
        // The larger eye on each axis: the game is offered one size for both (offer_common_size below).
        quad.nativeW = std::max(native0.w, native1.w);
        quad.nativeH = std::max(native0.h, native1.h);
        quad.maxW = views[0].maxImageRectWidth;
        quad.maxH = views[0].maxImageRectHeight;
        quad.maxSwapW = maxSwapW;
        quad.maxSwapH = maxSwapH;
        runtime_info(L"recommended_width", std::to_wstring(views[0].recommendedImageRectWidth));
        runtime_info(L"recommended_height", std::to_wstring(views[0].recommendedImageRectHeight));
        runtime_info(L"max_width", std::to_wstring(views[0].maxImageRectWidth));
        runtime_info(L"max_height", std::to_wstring(views[0].maxImageRectHeight));
        runtime_info(L"max_swapchain_width", std::to_wstring(maxSwapW));
        runtime_info(L"max_swapchain_height", std::to_wstring(maxSwapH));
    }
    // views4: ACE's "eye" holds one outer and one focus view side by side (views4_layout.h), so its
    // double-wide target holds all four.
    const Views4Layout& layout = experiment.views4Layout;
    const bool columns = experiment.views4 && game->qvfr_eye_columns();  // eye columns: views4_rect_eye_columns
    // One view size (qvfr_one_view_size): every view the larger of the outer and focus sizes, the column two high.
    const bool oneSize = columns && game->qvfr_one_view_size();
    // Separate views (qvfr_separate_views, LMU): every view an image of its own at one size, each eye offered one view.
    const bool separate = experiment.views4 && game->qvfr_separate_views();
    // (With separate views at least the layer floor: the game's menus fill the layer, its scene passes render inside it.)
    const double viewWidth = layout.layer_width();
    const double viewHeight = layout.layer_height();
    // Focus views in the adapter's own images (qvfr_focus_own_targets, ACC's API path): the game draws the periphery alone.
    const bool ownFocus = separate && game->qvfr_focus_own_targets();
    const double offerScale = ownFocus ? game->qvfr_offer_scale(layout) : 1.0;
    // Sim-QVFR off for this launch (views4 asked for, the game's start refused it): the native eye, as without Sim-QVFR,
    // never eye_scale's. A launch crop still narrows the views the game locates (views.cpp), so its share is kept: the
    // pixels per degree stay native.
    const bool offNative = !experiment.views4 && experiment.qvfrOffAtStart;
    const FovCrop offCrop = offNative ? experiment.crop() : FovCrop{};
    const double widthScale =
        experiment.views4 ? (ownFocus              ? layout.outer_width() * offerScale
                             : separate || oneSize ? viewWidth
                             : columns             ? layout.column_eye_width()
                                                   : layout.eye_width())
        : offNative       ? offCrop.kept_width()
                          : experiment.eyeScale * experiment.eyeShapeW *
                                (experiment.replayCompose ? experiment.crop().kept_width() : 1.0);
    const double heightScale =
        experiment.views4 ? (ownFocus   ? layout.outer_height() * offerScale
                             : separate ? viewHeight
                             : oneSize  ? 2 * viewHeight
                             : columns  ? layout.column_eye_height()
                                        : layout.eye_height())
        : offNative       ? offCrop.kept_height()
                          : experiment.eyeScale * experiment.eyeShapeH *
                                (experiment.replayCompose ? experiment.crop().kept_height() : 1.0);
    if (ownFocus && stereo && offerScale != 1.0)
        logf("views4: the game offered %.0f%% of the periphery's size: room in its targets beside its eyes, which it draws at "
             "the periphery's size in their corner", offerScale * 100);
    if (ownFocus && stereo)
        logf("views4: the game draws its two eyes alone at the periphery's %.2f x %.2f of the native eye; the focus views "
             "(%.2f x %.2f) are the adapter's own images", layout.outer_width(), layout.outer_height(), layout.focus,
             layout.focusHeight);
    else if ((oneSize || separate) && stereo &&
        (layout.outer_width() != layout.focus || layout.outer_height() != layout.focusHeight || layout.layerFloor > 0 ||
         layout.secondViewRoom))
        logf("views4: the game draws every view at one size: %.2f x %.2f of the native eye (outer asked %.2f x %.2f, "
             "focus %.2f x %.2f, layer floor %.2f)%s%s", viewWidth, viewHeight, layout.outer_width(), layout.outer_height(),
             layout.focus, layout.focusHeight, layout.layerFloor,
             separate ? ", each view an image of its own; the scene renders inside it at the views' sizes" : "",
             !layout.secondViewRoom ? ""
             : layout.secondViewBeside ? " (the outer view's shape: room for a focus view beside its eye)"
                                       : " (twice each way: room for a focus view beside its eye)");
    const bool resized =
        XR_SUCCEEDED(r) && views && countOutput &&
        (offNative ? widthScale != 1.0 || heightScale != 1.0 : experiment.eyeScale != 1.0 || experiment.views4);
    // wmr fixed output (decided at xrCreateSession, after this): the runtime's largest image rect taken per view, not
    // halved for ACE's double-wide swapchain (that cut the G2's eyes below recommended). Every other runtime as before.
    const bool perView = resized && stereo && experiment.wmrFixedOutputSetting != 0 &&
                         fixed_output_planned(experiment.wmrFixedOutputSetting, runtime_is_wmr(runtime_name(instance)),
                                              experiment.focusLayer != 0, experiment.focusLayerWmr);
    if (perView)
        logf(
            "wmr fixed output: the views offered within the runtime's largest image %ux%u per view%s, the pair within "
            "its largest swapchain image %ux%u",
            views[0].maxImageRectWidth, views[0].maxImageRectHeight, separate ? "" : " (not half of it)", maxSwapW,
            maxSwapH);
    OfferSize offerMax[2] = {{UINT32_MAX, UINT32_MAX}, {UINT32_MAX, UINT32_MAX}};  // each eye's clamp (resized)
    if (resized)
        for (uint32_t i = 0; i < *countOutput && i < capacity; ++i) {
            // ACE's swapchain is double-wide, so twice the width must stay within the runtime's maximum (a game with
            // separate views submits one view per eye); per view with wmr fixed output (quad/output_density.h).
            const uint32_t maxWidth = output_offer_max_width(views[i].maxImageRectWidth, maxSwapW, !separate, perView);
            const uint32_t maxHeight = output_offer_max_height(views[i].maxImageRectHeight, maxSwapH, perView);
            const uint32_t maxW = views[i].maxImageRectWidth ? std::max(64u, maxWidth) : UINT32_MAX;
            const uint32_t maxH = views[i].maxImageRectHeight ? std::max(64u, maxHeight) : UINT32_MAX;
            auto wanted = static_cast<uint32_t>(views[i].recommendedImageRectWidth * widthScale);
            auto wantedH = static_cast<uint32_t>(views[i].recommendedImageRectHeight * heightScale);
            // A game drawing both eyes side by side in its own targets (ACC's API path, its room offered): the pair within
            // a texture's 16384 pixels, both axes scaled down together (its eyes keep their shape; the adapter's room then
            // draws its focus views smaller to fit).
            if (ownFocus && offerScale > 1.0 && wanted > 8190) {
                const double down = 8190.0 / wanted;
                logf("views4: the game's room offered at %u px per eye is past the GPU's texture limit for its pair: "
                     "%.0f%% of it offered", wanted, down * 100);
                wanted = 8190;
                wantedH = static_cast<uint32_t>(wantedH * down);
            }
            if (experiment.views4 && wanted > maxW)
                logf("views4: eye width %u exceeds the runtime maximum %u; every view loses resolution, lower "
                     "periphery_scale or focus_density", wanted, maxW);
            views[i].recommendedImageRectWidth = std::clamp(wanted, 64u, maxW);
            views[i].recommendedImageRectHeight = std::clamp(wantedH, 64u, maxH);
            if (i < 2) offerMax[i] = {maxW, maxH};
        }
    // Both stereo eyes one size on every path (quad/output_density.h offer_common_size): the game paths take one view
    // size from view 0, and LMU refuses unequal views itself. Not resized (eye_scale 100%, QVFR off): the runtime's own
    // sizes, the larger of each axis within the smaller of the views' largest image rects. FOVs stay per eye.
    if (twoEyes) {
        const OfferSize max0 =
            resized ? offerMax[0] : offer_rect_limit(views[0].maxImageRectWidth, views[0].maxImageRectHeight);
        const OfferSize max1 =
            resized ? offerMax[1] : offer_rect_limit(views[1].maxImageRectWidth, views[1].maxImageRectHeight);
        const OfferSize both =
            offer_common_size({views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight},
                              {views[1].recommendedImageRectWidth, views[1].recommendedImageRectHeight}, max0, max1);
        for (uint32_t i = 0; i < 2; ++i) {
            views[i].recommendedImageRectWidth = both.w;
            views[i].recommendedImageRectHeight = both.h;
        }
        static std::atomic<bool> commonLogged[2] = {};  // once each: not resized, resized
        if (!commonLogged[resized ? 1 : 0].exchange(true))
            logf(
                "views: both eyes offered one size (%s): view 0 %ux%u, view 1 %ux%u natively%s; offered view 0 %ux%u, "
                "view 1 %ux%u (the larger of each axis, within the smaller maximum), the FOVs per eye",
                resized ? "resized" : "not resized: eye_scale 100% or QVFR off", native0.w, native0.h, native1.w,
                native1.h, unevenEyes ? " (they differ: uneven IPD?)" : "", views[0].recommendedImageRectWidth,
                views[0].recommendedImageRectHeight, views[1].recommendedImageRectWidth,
                views[1].recommendedImageRectHeight);
    }
    if (offNative && stereo)
        logf(
            "qvfr off: the game is offered the native eye size %ux%u (eye_scale %.0f%% not applied: Sim-QVFR is off "
            "for this launch)%s",
            views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight, experiment.eyeScale * 100,
            offCrop.on() ? "; the FOV crop's share of it, the crop still narrowing the game's views" : "");
    if (stereo) {
        std::lock_guard guard(quad.mutex);
        quad.reportedW = views[0].recommendedImageRectWidth;
        quad.reportedH = views[0].recommendedImageRectHeight;
    }
    if (stereo) {
        // The size a mod's texture widening rule of 0, 0 means (engine/texture_widen.h): noted before the game hears it.
        widen::note_offered(views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight);
        game->views_offered(views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight);
    }
    if (XR_SUCCEEDED(r) && views && countOutput)
        for (uint32_t i = 0; i < *countOutput && i < capacity; ++i)
            logf(
                "xrEnumerateViewConfigurationViews type=%d view=%u recommended=%ux%u max=%ux%u samples=%u "
                "max_swapchain=%ux%u",
                type, i, views[i].recommendedImageRectWidth, views[i].recommendedImageRectHeight,
                views[i].maxImageRectWidth, views[i].maxImageRectHeight, views[i].recommendedSwapchainSampleCount,
                maxSwapW, maxSwapH);
    // A baseline run sized to match a QVFR run's periphery eyes in pixels ([experiment] baseline_match=WxH, written by
    // the ACC test files from the QVFR run's log): the eye size it got next to the one it is meant to match.
    if (XR_SUCCEEDED(r) && views && stereo) {
        const std::wstring ini = experiment_ini();
        wchar_t match[32] = {};
        GetPrivateProfileStringW(L"experiment", L"baseline_match", L"", match, 32, ini.c_str());
        unsigned mw = 0, mh = 0;
        if (GetPrivateProfileIntW(L"experiment", L"baseline", 0, ini.c_str()) != 0 && swscanf_s(match, L"%ux%u", &mw, &mh) == 2) {
            const uint32_t w = views[0].recommendedImageRectWidth, h = views[0].recommendedImageRectHeight;
            const bool same = w == mw && h == mh;
            logf("experiment: baseline eyes %ux%u, the QVFR run's periphery eyes %ux%u: %s", w, h, mw, mh,
                 same ? "MATCH" : "DIFFER (the baseline isn't drawing the same pixels: set baseline_eye_scale to match)");
        }
    }
    return r;
}

// focus_layer on Windows Mixed Reality: composed instead for the session. focus_layer submits the game's periphery at
// its own size, smaller than the runtime's recommended one, and WMR shows such a projection view black
// (recon: layer/wmr-output-size). [experiment] focus_layer_wmr=1 keeps it on for a test. At xrCreateSession, before
// the game makes its swapchains: the output chain is then made as usual.
static void focus_layer_for_runtime(XrInstance instance) {
    const std::string name = runtime_name(instance);
    if (!runtime_is_wmr(name)) return;
    if (experiment.focusLayerWmr) {
        log_line(
            "focus_layer: kept on Windows Mixed Reality ([experiment] focus_layer_wmr=1, a test): it shows a "
            "projection view smaller than its recommended size black");
        return;
    }
    experiment.focusLayer = 0;
    log_line(
        "focus_layer: off on Windows Mixed Reality: it shows a projection view smaller than its recommended size "
        "black; composed instead");
}

// focus_layer with focus_layer_alpha unset: how the runtime blends the focus layer's feather. Pimax's runtime blends
// sRGB-encoded values and ignores XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT (mode 7); SteamVR,
// and any other runtime, as OpenXR says: in linear light (mode 8).
static void focus_layer_alpha_for_runtime(XrInstance instance) {
    const std::string name = runtime_name(instance);
    const bool known = !name.empty();
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool encoded = lower.find("pimax") != std::string::npos;
    experiment.focusLayerAlpha = encoded ? 7 : 8;
    logf("focus_layer: blend for the runtime %s: mode %d, the focus alone with its feather in alpha, premultiplied %s",
         known ? name.c_str() : "(unknown)", encoded ? 7 : 8,
         encoded ? "in sRGB-encoded values (Pimax blends those)" : "in linear light (as OpenXR says)");
}

// Varjo's runtime shares a released swapchain image with its compositor: a read after xrReleaseSwapchainImage comes
// back black or stale (issue 61). Other runtimes give the image as released.
static bool runtime_shares_released(const std::string& name) {
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.find("varjo") != std::string::npos;
}

// copy_at_release unset in the ini: on for a runtime that shares released images (runtime_shares_released), so the
// D3D11 compositor's reads at xrEndFrame aren't black; other runtimes skip the copy's GPU time and memory.
static void copy_at_release_for_runtime(XrInstance instance) {
    if (!experiment.views4ComposeD3D11 || game->qvfr_separate_views())
        return;  // not read from the game's swapchain image (LMU: its own eye images)
    const std::string name = runtime_name(instance);
    const bool known = !name.empty();
    experiment.copyAtRelease = runtime_shares_released(name);
    logf("experiment: copy_at_release for the runtime %s: %s", known ? name.c_str() : "(unknown)",
         experiment.copyAtRelease ? "on (Varjo shares a released image: composed from a copy taken at release)"
                                  : "off (the released image read at xrEndFrame; [experiment] copy_at_release=1 forces it)");
}

// The session the hang watch follows: a late event of the one before it (AMS2 makes two) mustn't stop it.
static std::atomic<XrSession> hangWatchSession{XR_NULL_HANDLE};

void hang_watch_session_state(XrSession session, XrSessionState state) {
    if (session != hangWatchSession.load()) return;
    if (state == XR_SESSION_STATE_STOPPING)
        hang_watch_stand_down("STOPPING");
    else if (state == XR_SESSION_STATE_LOSS_PENDING)
        hang_watch_stand_down("LOSS_PENDING");
    else if (state == XR_SESSION_STATE_EXITING)
        hang_watch_stand_down("EXITING");
}

bool fixed_stereo_fov(XrInstance instance, XrSystemId system, const std::string& name) {
    PFN_xrVoidFunction function = nullptr;
    XrViewConfigurationProperties properties{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
    const bool known = next.GetInstanceProcAddr &&
        XR_SUCCEEDED(next.GetInstanceProcAddr(instance, "xrGetViewConfigurationProperties", &function)) && function &&
        XR_SUCCEEDED(reinterpret_cast<PFN_xrGetViewConfigurationProperties>(function)(
            instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, &properties));
    // Quest Link can stretch a cropped image across the full eye. Apply the override by runtime
    // name because the same headset can use a different compositor.
    const bool link = name.starts_with("Oculus") || name.starts_with("Meta ");
    const bool fixed = link || (known && !properties.fovMutable);
    logf("FOV crop: stereo runtime %s, fovMutable=%s, %s", name.c_str(),
         known ? (properties.fovMutable ? "true" : "false") : "unknown",
         fixed ? "pad cropped eyes to the located FOV" : "submit the cropped FOV");
    return fixed;
}

XrResult XRAPI_CALL layerCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    const auto* binding = static_cast<const XrBaseInStructure*>(info->next);
    game->session_running(false);  // no views until it begins
    XrResult r = next.CreateSession(instance, info, session);
    logf("xrCreateSession result=%d bindingType=%d", r, binding ? binding->type : 0);
    if (XR_SUCCEEDED(r)) {
        report_session_start();
        profile_events_session_created(*session);  // before the game can poll an event for it
    }
    if (XR_SUCCEEDED(r))
        size_sweep_session_start();  // ([experiment] size_sweep: starts again in each session)
    if (XR_SUCCEEDED(r))
        gaze_session_created(instance, info->systemId);
    if (XR_SUCCEEDED(r))
        native_quad_plan(instance, info->systemId);  // begun as a quad view session if the runtime composes them
    if (XR_SUCCEEDED(r) && experiment.focusLayer) focus_layer_for_runtime(instance);
    // After focus_layer, before the game makes its swapchains: the output chain's size (views4_output_chain) follows it.
    if (XR_SUCCEEDED(r)) {
        const std::string name = runtime_name(instance);
        fixed_output_for_runtime(name);
        experiment.fixedStereoFov = experiment.views4ComposeD3D11 && fixed_stereo_fov(instance, info->systemId, name);
    }
    if (XR_SUCCEEDED(r) && experiment.focusLayer && experiment.focusLayerAlphaAuto)
        focus_layer_alpha_for_runtime(instance);
    if (XR_SUCCEEDED(r) && experiment.copyAtReleaseAuto)
        copy_at_release_for_runtime(instance);
    if (XR_SUCCEEDED(r)) {
        const std::string name = runtime_name(instance);
        framegen_copy_for_runtime(name, runtime_shares_released(name));
    }
    if (XR_SUCCEEDED(r)) {
        {
            std::lock_guard guard(quad.mutex);
            sessionGraphics = session_graphics(binding);
        }
        mirror_session_created(binding);  // the clean mirror's copy kit and thread (layer/mirror.h)
        hangWatchSession = *session;
        hang_watch_arm(experiment.hangWatchSeconds);
        log_async(true);  // while the session runs, the game's threads don't wait on the log's disk writes
        games::anticheat_session_check();  // a mod's game judged offline: its anti-cheat may be up by now
        game->session_created(experiment.probes);
        if (!experiment.probes)
            log_line("log-only probes and D3D12 trace off (probes=0)");
        if (binding && binding->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            ID3D11Device* device = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(binding)->device;
            d3d11_capture_start(device, experiment.d3d11CaptureFrame);
            // The focus-image path (a mod's focus_images table) composes on D3D12 only: a D3D11 game that took it gets
            // no focus views (its eyes go out as drawn), and the log says why.
            if (experiment.apiPath)
                logf("session: %ls's mod offers focus images, a D3D12 path, but the game is D3D11: no QVFR this session "
                     "(a D3D11 mod returns no focus_images table)",
                     game->info()->name);
            if (experiment.views4ComposeD3D11 || game->observes_d3d11() || game->adapter_qvfr())
                game->d3d11_session(device);
            if (experiment.views4 || experiment.measure) {  // as D3D12 below: the overlay's GPU split and busiest thread
                const SessionGraphics graphics{nullptr, nullptr, device};
                if (LUID adapter{}; graphics.adapter_luid(adapter))
                    gpu_load_start(static_cast<uint32_t>(adapter.HighPart), adapter.LowPart);
                cpu_load_start();
                cpu_placement_start();
                if (experiment.views4ComposeD3D11)
                    d3d11_compose_timer_start(device);
            }
        }
        if (binding && binding->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
            const auto* d3d12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(binding);
            if (experiment.probes)
                d3d12_trace_start(d3d12->device);
            if (experiment.views4)  // before ACE makes its renderer: what VRAM follows the resolution
                vram_census_start(d3d12->device);
            if (experiment.dred)
                dred_watch(d3d12->device);
            if ((experiment.passCensus || experiment.uavBarriers) && pass_census_start(d3d12->device)) {
                pass_census_set_uav_barriers(experiment.uavBarriers);
                if (experiment.uavBarriers)
                    log_line("pass census: a UAV barrier follows every dispatch (pass_census_uav_barriers)");
                if (experiment.passCensus) {
                    pass_census_watch(experiment.passCensusWatch);
                    pass_census_arm(experiment.passCensusFrame, 10);
                }
            }
            // The focus views drawn by the game's adapter at the D3D12 level (quad/focus_images.h; ACE's API path):
            // cost probes (1/2) or the focus views (3).
            if (FocusImages* images = experiment.replayProbe ? focus_images() : nullptr)
                images->start(focus_images_start(d3d12->device, d3d12->queue));
            if (experiment.d3d12Debug)
                d3d12_debug_attach(d3d12->device);
            std::lock_guard guard(quad.mutex);
            quad.device = d3d12->device;
            quad.queue = d3d12->queue;
            // views4: up to ACE's eye-image release (and the composition); baseline (measure, no four views): up to
            // the release of the swapchain the game submits (measuredEyeChain), its own frame.
            if ((experiment.views4 || experiment.measure || experiment.replayCompose) && experiment.gpuFrameTiming)
                gpu_frame_timer_start(d3d12->device, d3d12->queue);
            if (experiment.views4 || experiment.measure) {  // the whole GPU's and ACE's threads' load (the overlay, the log)
                const LUID adapter = d3d12->device->GetAdapterLuid();
                gpu_load_start(static_cast<uint32_t>(adapter.HighPart), adapter.LowPart);
                cpu_load_start();
                cpu_placement_start();
            }
            log_vram("session start");  // then every 900 frames ("vram:", "gpu watch:")
        }
    }
    return r;
}

namespace {

// endFrames is process-wide and can be unchanged across a session restart.
void cancel_pending_profile() {
    if (profileNotice.capture.cancel())
        log_line("cpu profile: session ended before the pending capture started, request cancelled");
    if (profileNotice.until) {
        menu.model.notice.clear();
        menu.dirty = true;
    }
    profileNotice = {};
}

}  // namespace

XrResult XRAPI_CALL layerDestroySession(XrSession session) {
    cancel_pending_profile();
    size_sweep_session_end();  // ([experiment] size_sweep: no swept step kept past the session)
    deferred_destroys_flush("before the session goes");
    deferred_destroys_frame_thread(0);
    game->session_running(false);
    turboWait.stop();  // no runtime wait of the session's left on the worker
    framegen_session_destroyed();  // its own swapchains, before the session's
    mirror_session_destroyed();    // its thread, window and shared slots, before the game's device can go
    gpu_watch_stop();              // drain report and clock workers before probe shutdown and the final ini sync
    // First: the gaze thread locates spaces in the runtime; nothing of the session may go while it still runs (it crashed
    // inside the runtime at a game exit, with the teardown below under way).
    gaze_thread_stop();
    gaze_trace_session_ended();  // after the thread: its last lookups written
    native_quad_session_ended();
    offered_quad_session_ended();
    hang_watch_disarm();
    ini_worker_sync();  // the menu's and hotkeys' last changes reach the ini
    menu_shutdown();  // its swapchain and space belong to the session
    osd_shutdown();
    clock_shutdown();
    eye_off_session_ended();
    submit_trace_session_ended();
    game->session_destroyed();
    simqvfr::upscale::session_ended();  // the upscaler service's features and NGX / FSR, if the mod didn't stop it
    simqvfr::vectors::session_ended();  // the vector helper's textures, after the mod let go of what it handed out
    dred_stop();
    d3d11_capture_stop();
    {
        std::lock_guard guard(v4d3d11.mutex);
        v4d3d11.compositor.shutdown();
        v4d3d11.chains.clear();
        v4d3d11.outChain = XR_NULL_HANDLE;  // the session's: destroyed with it
        v4d3d11.outImages.clear();
        v4d3d11.outLast = v4d3d11.focusLast = UINT32_MAX;
        v4d3d11_framegen_copies_end();
        v4d3d11.outDensity = {};
        v4d3d11.retiredChain = XR_NULL_HANDLE;  // also the session's
        v4d3d11.retiredFrames = 0;
        v4d3d11.growFailed = false;
        v4d3d11.failed = false;
        if (v4d3d11.fixedUpscaled || v4d3d11.fixedResubmitted || v4d3d11.fixedGameChain)
            logf("wmr fixed output: this session's D3D11 frames: %llu with the game's eyes enlarged (nothing composed), "
                 "%llu with our chain's last image again, %llu on the game's own chain",
                 static_cast<unsigned long long>(v4d3d11.fixedUpscaled),
                 static_cast<unsigned long long>(v4d3d11.fixedResubmitted),
                 static_cast<unsigned long long>(v4d3d11.fixedGameChain));
        v4d3d11.fixedLastValid = false;  // our chain goes with the session
        v4d3d11.fixedUpscaled = v4d3d11.fixedResubmitted = v4d3d11.fixedGameChain = 0;
        v4d3d11.focusChain = XR_NULL_HANDLE;  // also the session's
        v4d3d11.focusImages.clear();
        v4d3d11.focusW = v4d3d11.focusH = 0;
        v4d3d11.focusFailed = false;
        for (ID3D11RenderTargetView* t : v4d3d11.padTargets)
            if (t)
                t->Release();
        v4d3d11.padTargets.clear();
        v4d3d11.padChain = v4d3d11.padRetired = XR_NULL_HANDLE;  // the session's
        v4d3d11.padImages.clear();
        v4d3d11.padFormat = 0;
        v4d3d11.padW = v4d3d11.padH = 0;
        v4d3d11.padRetiredFrames = 0;
        v4d3d11.padFailed = false;
        v4d3d11.padGradeFailed = false;
        v4d3d11.padGradeRetry = 0;
        v4d3d11.padGradeLogged = false;
        v4d3d11.gradeLayerLogged = false;
        v4d3d11.gradeState = 0;
        if (v4d3d11.padded)
            logf("native quad views: %llu frames with views 0-1 padded out to the runtime's eyes (%llu of them without "
                 "focus views)",
                 static_cast<unsigned long long>(v4d3d11.padded),
                 static_cast<unsigned long long>(v4d3d11.paddedEyesOnly));
        v4d3d11.padded = 0;
        v4d3d11.paddedEyesOnly = 0;
        v4d3d11.outPending = v4d3d11.focusPending = v4d3d11.padPending = {};  // gone with their chains
        v4d3d11.loggedTexelsPerPixel = 0;
        v4d3d11.layered = 0;
    }
    {
        // No tracker: asked for ~10 s with the Foveation eye tracked, and neither the eye gaze extension nor the
        // runtime's own foveation (runtime composition: it moved its focus views, native_quad.cpp wrote "1") tracked.
        // Not after a Fixed session: its lookups run only for a live switch (issue 39's false "no samples").
        bool runtimeMoved = false;
        {
            std::lock_guard guard(nativeQuad.gazeMutex);
            runtimeMoved = nativeQuad.gazeMoves > 0;
        }
        std::lock_guard guard(gaze.mutex);
        if (gaze.wantedQueries > 900 && gaze.tracked == 0 && !runtimeMoved) {
            logf("gaze: no tracked sample in this session's %llu eye-tracked lookups: the launcher is told (runtime.ini "
                 "eye_tracking=0) and says so until the next game start",
                 static_cast<unsigned long long>(gaze.wantedQueries));
            runtime_info(L"eye_tracking", L"0");
        }
    }
    {
        std::lock_guard guard(quad.mutex);
        quad.v4Composed = quad.v4FovValid = false;
    }
    {
        std::lock_guard guard(v4outline.mutex);
        v4outline.outline.shutdown();
        v4outline.ready = v4outline.failed = v4outline.fovValid = false;
        v4outline.chain = XR_NULL_HANDLE;
        v4outline.images.clear();
        v4outline.acquired.clear();
    }
    {
        std::lock_guard guard(quad.mutex);
        quad.compositor.shutdown();
        quad.appChain = quad.outChain = quad.focusChain = XR_NULL_HANDLE;  // (the runtime's: gone with the session)
        quad.focusImages.clear();
        quad.focusPending = {};
        quad.focusW = quad.focusH = quad.focusWantW = quad.focusWantH = 0;
        quad.focusFailed = quad.v4Layered = quad.outDeferred = false;
        quad.upChain = XR_NULL_HANDLE;  // (destroyed with its session, or with the eye chain below)
        quad.upImages.clear();
        quad.upPending = {};
        quad.upW = quad.upH = quad.upWantW = quad.upWantH = 0;
        quad.upFailed = quad.layerPeripheryOwn = false;
        fixed_output_reset();
        quad.appImages.clear();
        quad.outImages.clear();
        quad.fgEyes.clear();
        quad.fgLast = quad.fgSubmitted = UINT32_MAX;
        quad.v4Tag = {};  // (the chain's images gone: no tag kept across chains)
        quad.v4EyesAlone = false;
        quad.outPending = {};
        quad.outDensity = {};
        quad.device = nullptr;
        quad.queue = nullptr;
        sessionGraphics = {};
        // The helmet's layer goes with the session; its pieces load again into the next one's compositor.
        helmet_layer_release();
        quad.helmetLayerFailed = false;
        quad.helmetBandsLogged.clear();
        for (int p = 0; p < 3; ++p) {
            quad.helmetPiecesTried[p].clear();
            quad.helmetPiecesWritten[p] = {};
        }
        quad.helmetHinted.clear();
        quad.helmetPiecesLoaded = false;
    }
    gpu_frame_timer_stop();
    d3d11_compose_timer_stop();
    measuredEyeChain = XR_NULL_HANDLE;  // the session's swapchain
    gpu_load_stop();
    cpu_load_stop();
    cpu_placement_stop();
    cpu_isolation_end();
    log_async(false);  // the session's last lines written before it goes
    pad_watch_stop();
    {
        std::lock_guard guard(gaze.mutex);  // the session's spaces and attachment go with it
        gaze.space = gaze.gameSpace = XR_NULL_HANDLE;
        gaze.attached = false;
        gaze.appSyncs = gaze.lapseSyncs = 0;
        gaze.appSyncQpc = 0;
        gaze.appSets.clear();
    }
    profile_events_session_destroyed(session);  // a change still queued for it is not the next session's
    log_line("xrDestroySession");
    return next.DestroySession(session);
}

namespace {

TurboBlock turboShown = TurboBlock::Off;  // the state last logged (the game's xrWaitFrame thread)
// The game's xrBeginFrame and xrEndFrame calls this session: more ends than begins is a frame generator above the layer.
std::atomic<uint64_t> gameBegins{0}, gameEnds{0};

// Whether turbo is armed for this xrWaitFrame, its changes logged.
bool turbo_armed(const XrFrameWaitInfo* info, const XrFrameState* state) {
    const bool wanted = experiment.turbo.load(std::memory_order_relaxed);
    const bool vectorXr = experiment.vectorXrLoaded ||
                          turbo_frames_generated(gameBegins.load(std::memory_order_relaxed),
                                                 gameEnds.load(std::memory_order_relaxed));
    const TurboBlock b = turbo_block(wanted, experiment.cpuSettings, vectorXr, (info && info->next) || state->next,
                                     framegen_paced::has_session() || framegen_paced_d3d12::has_session());
    if (b != turboShown) {
        // Off from the start is the default: said once at load (config.cpp), not here.
        log_line(turbo_log_line(b));
        turboShown = b;
    }
    return b == TurboBlock::None;
}

// The frame's wait as the overlay, the optimizer and the pacing line count it: the steady period, and how long the
// game was held (in xrWaitFrame, or with turbo in xrBeginFrame).
void frame_waited(XrDuration predictedPeriod, double waitMs) {
    std::lock_guard guard(reportWaitMutex);
    const XrDuration period = pacing_waited(predictedPeriod);
    osd_waited(period);  // the overlay's and the optimizer's budget: the steady period, not a half-rate spell
    if ((experiment.views4 || experiment.measure) && pacing.wait.size() < 4 * kCpuReportFrames) {
        pacing.wait.push_back(static_cast<float>(waitMs));
        pacing.periodMs = static_cast<double>(period) / 1e6;
    }
}

}  // namespace

void turbo_frame_ended() { gameEnds.fetch_add(1, std::memory_order_relaxed); }

XrResult XRAPI_CALL layerEndSession(XrSession session) {
    if (turboWait.drain())  // the runtime's wait in flight finishes before the session ends
        log_line("turbo: a pending wait joined at xrEndSession");
    framegen_session_ended(session);  // an early wait in flight finishes before the session ends
    const XrResult r = next.EndSession(session);
    if (XR_SUCCEEDED(r)) cancel_pending_profile();
    if (XR_SUCCEEDED(r) && session == hangWatchSession.load())
        hang_watch_stand_down("xrEndSession");  // after the call: one stuck in the runtime is still a hang
    return r;
}

XrResult XRAPI_CALL layerWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    frame_threads_note(FrameCall::kWait);  // ([experiment] frame_threads_log: the game's thread)
    // Frame generation (layer/framegen.h) fills the slot before the game's when armed.
    if (state && experiment.framegen) {
        const bool vectorXr = experiment.vectorXrLoaded ||
                              turbo_frames_generated(gameBegins.load(std::memory_order_relaxed),
                                                     gameEnds.load(std::memory_order_relaxed));
        XrResult r = XR_SUCCESS;
        double waitMs = 0;
        if (framegen_wait(session, info, state, vectorXr, r, waitMs)) {
            if (XR_SUCCEEDED(r)) {
                frame_waited(state->predictedDisplayPeriod, waitMs);
                osd_wait_returned(waitMs);
                framegen_game_waited(state->predictedDisplayPeriod, waitMs);
            }
            return r;
        }
    }
    // Turbo (layer/turbo.h) takes the frame loop over when armed.
    const bool armed = state && turbo_armed(info, state);
    if (state && (armed || turboWait.active())) {
        if (!armed && ((info && info->next) || state->next)) {
            turboWait.drain();  // chained structures: the runtime's own wait with the game's structures, below
        } else {
            // A copy of the game's wait info: the worker calls the runtime after this call has returned.
            const bool hasInfo = info != nullptr;
            const TurboWait::RealWait real = [session, hasInfo](XrFrameState& s) {
                XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
                return next.WaitFrame(session, hasInfo ? &waitInfo : nullptr, &s);
            };
            const int64_t t0 = qpc_now();
            TurboWait::Waited w;
            const XrResult r = turboWait.wait(armed, real, *state, w);
            if (XR_SUCCEEDED(r)) {
                const double waitMs = (qpc_now() - t0) * cpu.msPerTick;
                if (w.kind != TurboWait::Kind::Async)
                    frame_waited(w.real.predictedDisplayPeriod, waitMs);
                osd_wait_returned(w.kind == TurboWait::Kind::Async ? 0.0 : waitMs);  // the frame's work starts here
            }
            return r;
        }
    }
    const int64_t t0 = qpc_now();
    const XrResult r = next.WaitFrame(session, info, state);
    if (XR_SUCCEEDED(r)) {
        frame_latency_waited(state->predictedDisplayTime, false);  // (frame latency: recorded at its xrBeginFrame)
        const double waitMs = (qpc_now() - t0) * cpu.msPerTick;
        frame_waited(state->predictedDisplayPeriod, waitMs);
        osd_wait_returned(waitMs);
        framegen_game_waited(state->predictedDisplayPeriod, waitMs);  // (Automatic 2x: the game's need, its hold left out)
    }
    return r;
}

XrResult XRAPI_CALL layerBeginFrame(XrSession session, const XrFrameBeginInfo* info) {
    frame_threads_note(FrameCall::kBegin);
    // Turbo: the runtime's wait for this frame, started in the game's xrWaitFrame, finishes before the runtime's
    // xrBeginFrame (its wait, begin, end order). Its hold is the frame's wait for the overlay and the pacing line.
    gameBegins.fetch_add(1, std::memory_order_relaxed);
    if (const TurboWait::Begun b = turboWait.begin(); b.joined) {
        if (XR_FAILED(b.result)) {
            logf("turbo: the runtime's xrWaitFrame failed (%d); xrBeginFrame returns it, the next wait is the game's own",
                 b.result);
            return b.result;
        }
        const int64_t heldTicks = static_cast<int64_t>(static_cast<double>(b.heldNs) * static_cast<double>(qpc_ms(1000)) / 1e9);
        const double heldMs = static_cast<double>(b.heldNs) / 1e6;
        frame_waited(b.real.predictedDisplayPeriod, heldMs);
        osd_wait_held(heldMs, heldTicks);
        const XrResult r = next.BeginFrame(session, info);
        if (XR_SUCCEEDED(r)) {
            gpu_frame_timer_mark(GpuMark::kBegin);
            frame_latency_began(xr_clock::qpc_ns());  // (frame latency: the frame's start)
        }
        return r;
    }
    const XrResult r = next.BeginFrame(session, info);
    if (XR_SUCCEEDED(r)) {
        gpu_frame_timer_mark(GpuMark::kBegin);
        frame_latency_began(xr_clock::qpc_ns());  // (frame latency: the frame's start)
        framegen_began(session);  // frame generation: the runtime's wait for the slot after starts now
    }
    return r;
}

XrResult XRAPI_CALL layerBeginSession(XrSession session, const XrSessionBeginInfo* info) {
    gameBegins = gameEnds = 0;  // turbo's frame generator count, per session
    XrResult r = next.BeginSession(session, info);
    logf("xrBeginSession viewConfig=%d result=%d", info->primaryViewConfigurationType, r);
    if (XR_SUCCEEDED(r)) {
        if (!game->attaches_action_sets())  // no OpenXR input of its own (LMU): the gaze set by itself
            gaze_attach_alone(session);
        game->session_running(true);
        hang_watch_begin();  // if it stood down at the last stop
    }
    return r;
}

namespace {

// Takes ACE's double-wide eye swapchain as the quad input and creates the output swapchain.
void quad_adopt_chain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain chain) {
    std::lock_guard guard(quad.mutex);
    if (quad.appChain || !quad.device || !quad.nativeW || !quad.reportedH || !info->height)
        return;
    // The double-wide eye target, matched by shape rather than exact width: ACE's own VR resolution
    // setting scales it from what it was offered. The compositor reads the image rects ACE submits.
    const double wanted = 2.0 * quad.reportedW / quad.reportedH;
    const double aspect = static_cast<double>(info->width) / info->height;
    if (std::abs(aspect / wanted - 1) > 0.03) {
        logf("quad: %ux%u is not ACE's double-wide eye target (offered %ux%u per eye); not adopted", info->width,
             info->height, quad.reportedW, quad.reportedH);
        return;
    }
    if (info->arraySize != 1 || info->sampleCount != 1) {
        logf("quad: eye target %ux%u has array=%u samples=%u, which the compositor cannot read; ACE runs unchanged",
             info->width, info->height, info->arraySize, info->sampleCount);
        return;
    }
    if (!quad.compositor.initialize(quad.device, quad.queue, static_cast<DXGI_FORMAT>(info->format))) {
        log_line("quad: compositor unavailable; ACE runs unchanged");
        return;
    }
    XrSwapchainCreateInfo out = *info;
    out.next = nullptr;
    // At the focus density's size (quad/output_density.h; made once, not grown live).
    views4_output_chain(quad.outDensity);
    out.width = 2 * quad.outDensity.eyeW;
    out.height = quad.outDensity.eyeH;
    out.mipCount = 1;
    out.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    quad.outInfo = out;
    quad.outSession = session;
    // focus_layer on ACE's API path (frame generation off: config.cpp): made only when a frame must be composed.
    quad.outDeferred = experiment.focusLayer && experiment.replayCompose;
    if (!quad.outDeferred && !quad_output_chain())
        return;  // (quad pipeline off, logged)
    quad.appChain = chain;
    quad.appW = info->width;
    quad.appH = info->height;
    quad.format = static_cast<DXGI_FORMAT>(info->format);
    logf("quad: ACE eye chain %p %ux%u (%.2fx the %ux%u offered: ACE's own resolution setting) -> output chain %p "
         "%ux%u%s, focus %.0f%% of the FOV, feather %.0f%%",
         static_cast<void*>(chain), info->width, info->height, info->height / static_cast<double>(quad.reportedH),
         quad.reportedW, quad.reportedH, static_cast<void*>(quad.outChain), out.width, out.height,
         quad.outDeferred ? " not made (focus_layer: made only if a frame must be composed: the helmet on, a fallback)" : "",
         experiment.focusFraction * 100, experiment.feather * 100);
}

}  // namespace

bool quad_output_chain() {
    if (quad.outChain)
        return true;
    XrSwapchain outChain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(quad.outSession, &quad.outInfo, &outChain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(outChain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(outChain, count, &count,
                                          reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r)) {
        logf("quad: output swapchain %ux%u failed (%d); %s", quad.outInfo.width, quad.outInfo.height, r,
             quad.outDeferred ? "this frame goes out as ACE drew it" : "quad pipeline off");
        if (outChain)
            next.DestroySwapchain(outChain);
        quad.outDeferred = false;  // tried once: not again
        return false;
    }
    quad.outChain = outChain;
    quad.outImages.clear();
    for (const auto& image : images)
        quad.outImages.push_back(image.texture);
    if (quad.outDeferred)
        logf("quad: output chain %p %ux%u (%u images) made now: a frame to compose (focus_layer: the helmet on, or "
             "its fallback)", static_cast<void*>(outChain), quad.outInfo.width, quad.outInfo.height, count);
    return true;
}

namespace {

}  // namespace

XrResult XRAPI_CALL layerCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    XrResult r = next.CreateSwapchain(session, info, swapchain);
    logf("xrCreateSwapchain %ux%u array=%u faces=%u mips=%u samples=%u format=%lld usage=0x%llx flags=0x%llx "
         "result=%d handle=%p",
         info->width, info->height, info->arraySize, info->faceCount, info->mipCount, info->sampleCount,
         static_cast<long long>(info->format), static_cast<unsigned long long>(info->usageFlags),
         static_cast<unsigned long long>(info->createFlags), r, XR_SUCCEEDED(r) ? static_cast<void*>(*swapchain) : nullptr);
    if (XR_SUCCEEDED(r)) {
        std::lock_guard guard(chainMutex);
        chainSizes[*swapchain] = {info->width, info->height};
    }
    if (XR_SUCCEEDED(r) && views4_outline_on()) {
        std::lock_guard guard(v4outline.mutex);
        v4outline.formats[*swapchain] = info->format;
    }
    if (XR_SUCCEEDED(r) && v4d3d11_tracks_chains()) {
        std::lock_guard guard(v4d3d11.mutex);
        v4d3d11.chains[*swapchain].format = info->format;
    }
    // wmr fixed output: the compositor's shaders now (seconds before FOCUSED on WMR), not in the first frame the
    // runtime shows (issue 32).
    if (XR_SUCCEEDED(r) && v4d3d11_tracks_chains() && (info->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT))
        v4d3d11_prepare(info->format);
    if (XR_SUCCEEDED(r) && (experiment.views4Compose || experiment.replayCompose) &&
        (info->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT))
        quad_adopt_chain(session, info, *swapchain);
    return r;
}

XrResult XRAPI_CALL layerEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t capacity, uint32_t* countOutput,
                                                  XrSwapchainImageBaseHeader* images) {
    XrResult r = next.EnumerateSwapchainImages(swapchain, capacity, countOutput, images);
    if (XR_SUCCEEDED(r) && capacity > 0 && images && images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR &&
        experiment.d3d11CaptureFrame)
        d3d11_capture_images(swapchain, reinterpret_cast<const XrSwapchainImageD3D11KHR*>(images),
                             std::min(*countOutput, capacity));
    if (XR_SUCCEEDED(r) && capacity > 0 && images && images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR &&
        v4d3d11_tracks_chains()) {
        std::lock_guard guard(v4d3d11.mutex);
        if (auto it = v4d3d11.chains.find(swapchain); it != v4d3d11.chains.end()) {
            const auto* d3d11Images = reinterpret_cast<const XrSwapchainImageD3D11KHR*>(images);
            it->second.images.clear();
            for (uint32_t i = 0; i < *countOutput && i < capacity; ++i)
                it->second.images.push_back(d3d11Images[i].texture);
        }
    }
    // Every other chain (D3D11, ...) once, the first time its images are handed over (D3D12's line is below, each time).
    if (XR_SUCCEEDED(r) && capacity > 0 && images && countOutput && images->type != XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR) {
        static std::mutex seenMutex;
        static std::set<XrSwapchain> seen;  // (a handle reused after a destroy is not logged again)
        std::pair<uint32_t, uint32_t> size{0, 0};
        {
            std::lock_guard guard(chainMutex);
            if (auto it = chainSizes.find(swapchain); it != chainSizes.end()) size = it->second;
        }
        bool first = false;
        {
            std::lock_guard guard(seenMutex);
            first = seen.insert(swapchain).second;
        }
        if (first)
            logf("xrEnumerateSwapchainImages chain=%p %ux%u images=%u type=%s", static_cast<void*>(swapchain),
                 size.first, size.second, *countOutput,
                 images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR ? "D3D11" : "other");
    }
    if (XR_FAILED(r) || capacity == 0 || !images || images->type != XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR)
        return r;
    std::pair<uint32_t, uint32_t> size{0, 0};
    {
        std::lock_guard guard(chainMutex);
        if (auto it = chainSizes.find(swapchain); it != chainSizes.end())
            size = it->second;
    }
    auto* d3d12Images = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
    for (uint32_t i = 0; i < *countOutput && i < capacity; ++i)
        d3d12_trace_register_image(d3d12Images[i].texture, size.first, size.second, i);
    if (mv12::running()) {  // (the multi-view service traces the final pass back from these)
        std::vector<ID3D12Resource*> textures;
        for (uint32_t i = 0; i < *countOutput && i < capacity; ++i) textures.push_back(d3d12Images[i].texture);
        mv12::swapchain_images(swapchain, textures.data(), static_cast<uint32_t>(textures.size()));
    }
    {
        std::lock_guard guard(quad.mutex);
        if (swapchain == quad.appChain) {
            quad.appImages.clear();
            for (uint32_t i = 0; i < *countOutput && i < capacity; ++i)
                quad.appImages.push_back(d3d12Images[i].texture);
        }
    }
    if (views4_outline_on()) {
        std::lock_guard guard(v4outline.mutex);
        auto& list = v4outline.images[swapchain];
        list.clear();
        for (uint32_t i = 0; i < *countOutput && i < capacity; ++i)
            list.push_back(d3d12Images[i].texture);
    }
    logf("xrEnumerateSwapchainImages chain=%p %ux%u images=%u registered for D3D12 tracing",
         static_cast<void*>(swapchain), size.first, size.second, *countOutput);
    return r;
}

XrResult XRAPI_CALL layerAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info,
                                               uint32_t* index) {
    const XrResult r = next.AcquireSwapchainImage(swapchain, info, index);
    if (XR_SUCCEEDED(r)) frame_threads_note(FrameCall::kAcquire, swapchain);
    if (XR_SUCCEEDED(r))
        game->swapchain_acquired(swapchain, *index, next.EnumerateSwapchainImages);
    if (XR_SUCCEEDED(r) && experiment.d3d11CaptureFrame)
        d3d11_capture_acquired(swapchain, *index);
    if (XR_SUCCEEDED(r) && v4d3d11_tracks_chains()) {
        std::lock_guard guard(v4d3d11.mutex);
        if (auto it = v4d3d11.chains.find(swapchain); it != v4d3d11.chains.end())
            it->second.acquired = *index;
    }
    if (XR_SUCCEEDED(r) && views4_outline_on()) {
        std::lock_guard guard(v4outline.mutex);
        v4outline.acquired[swapchain] = *index;
    }
    if (XR_SUCCEEDED(r) && (experiment.views4Compose || experiment.replayCompose)) {
        std::lock_guard guard(quad.mutex);
        if (swapchain == quad.appChain) {
            quad.appAcquired = *index;
            // (its live tag from an earlier frame no longer trusted: only this frame's final pass sets it again)
            if (experiment.replayCompose && *index < quad.appImages.size())
                mv12::image_tag_acquired(quad.appImages[*index]);
        }
    }
    return r;
}

// Everything kept for the game's swapchain goes before it does (its raw image pointers would dangle, and the runtime
// may hand the handle value out again): its size, the outline's and the D3D11 compositor's images, the game adapter's
// (ATS's corner), and, for the eye chain the quad pipeline adopted, the adoption with its output chain, so a chain
// made again (a game's settings change) is adopted afresh.
namespace {
std::mutex deferredMutex;
std::vector<XrSwapchain> deferredDestroys;
std::atomic<DWORD> frameThread{0};
}  // namespace

void deferred_destroys_frame_thread(DWORD thread) { frameThread.store(thread, std::memory_order_relaxed); }

void deferred_destroys_flush(const char* where) {
    std::vector<XrSwapchain> list;
    {
        std::lock_guard guard(deferredMutex);
        if (deferredDestroys.empty())
            return;
        list.swap(deferredDestroys);
    }
    for (XrSwapchain s : list) {
        const XrResult r = next.DestroySwapchain(s);
        logf("xrDestroySwapchain handle=%p: destroyed now, %s (result %d)", static_cast<void*>(s), where, static_cast<int>(r));
    }
}

XrResult XRAPI_CALL layerDestroySwapchain(XrSwapchain swapchain) {
    logf("xrDestroySwapchain handle=%p", static_cast<void*>(swapchain));
    framegen_swapchain_destroyed(swapchain);  // a kept frame showing it isn't shown again
    if (mv12::running()) mv12::swapchain_gone(swapchain);
    {
        std::lock_guard guard(chainMutex);
        chainSizes.erase(swapchain);
    }
    {
        std::lock_guard guard(v4outline.mutex);
        v4outline.formats.erase(swapchain);
        v4outline.images.erase(swapchain);
        v4outline.acquired.erase(swapchain);
        if (v4outline.chain == swapchain)
            v4outline.chain = XR_NULL_HANDLE;  // taken again from the next frame's projection layer
    }
    {
        std::lock_guard guard(v4d3d11.mutex);
        v4d3d11.chains.erase(swapchain);
    }
    {
        std::lock_guard guard(quad.mutex);
        if (swapchain == quad.appChain) {
            log_line("quad: the game destroyed its adopted eye chain: output chain and compositor released, the next "
                     "eye chain is adopted");
            if (quad.outChain)
                next.DestroySwapchain(quad.outChain);  // a pending (acquired) image goes with it
            if (quad.focusChain)
                next.DestroySwapchain(quad.focusChain);  // focus_layer's: made again for the next eye chain
            if (quad.upChain)
                next.DestroySwapchain(quad.upChain);
            quad.appChain = quad.outChain = quad.focusChain = XR_NULL_HANDLE;
            quad.focusImages.clear();
            quad.focusPending = {};
            quad.focusW = quad.focusH = quad.focusWantW = quad.focusWantH = 0;
            quad.focusFailed = quad.v4Layered = quad.outDeferred = false;
        quad.upChain = XR_NULL_HANDLE;  // (destroyed with its session, or with the eye chain below)
        quad.upImages.clear();
        quad.upPending = {};
        quad.upW = quad.upH = quad.upWantW = quad.upWantH = 0;
        quad.upFailed = quad.layerPeripheryOwn = false;
            fixed_output_reset();
            quad.appImages.clear();
            quad.outImages.clear();
            quad.fgEyes.clear();
            quad.fgLast = quad.fgSubmitted = UINT32_MAX;
            quad.v4Tag = {};  // (the chain's images gone: no tag kept across chains)
            quad.v4EyesAlone = false;
            quad.outPending = {};
            quad.outDensity = {};
            quad.appAcquired = 0;
            quad.v4Composed = false;
            // The compositor was made for that chain's format; the helmet's pieces load again into the next one.
            quad.compositor.shutdown();
            for (int p = 0; p < 3; ++p) {
                quad.helmetPiecesTried[p].clear();
                quad.helmetPiecesWritten[p] = {};
            }
            quad.helmetPiecesLoaded = false;
        }
    }
    XrSwapchain measured = swapchain;
    measuredEyeChain.compare_exchange_strong(measured, XR_NULL_HANDLE);
    game->swapchain_destroyed(swapchain);
    if (const DWORD ft = frameThread.load(std::memory_order_relaxed);
        game->defer_swapchain_destroy() && ft && ft != GetCurrentThreadId()) {
        std::lock_guard guard(deferredMutex);
        deferredDestroys.push_back(swapchain);
        logf("xrDestroySwapchain handle=%p: on thread %lu, not the frame thread %lu: destroyed at the next xrEndFrame",
             static_cast<void*>(swapchain), GetCurrentThreadId(), ft);
        return XR_SUCCESS;
    }
    return next.DestroySwapchain(swapchain);
}

}  // namespace simqvfr::layer
