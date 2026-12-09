// Quad views offered to the game (GameFeatures::quadViewsOffer: ACE since 0.10, which renders quad views itself when the
// runtime offers XR_VARJO_quad_views) on a runtime that doesn't offer them (Pimax's, SteamVR's, ...). The launcher lists
// the extension in this launch's layer manifest (launch_plan.cpp write_run_folder), so the game sees it; the layer takes
// it off the instance before the runtime sees it, and translates at its top edge: the game runs a PRIMARY_QUAD_VARJO
// session of four views (0-1 the eyes, 2-3 the focus views), the rest of this layer and the runtime a stereo one.
//
// Step 1 (a diagnostic build): the game's focus views are located (fixed, the focus box straight ahead) and sized, and
// everything the game does with them is logged ("quad offer:" lines); its frames go to the headset as its two eyes
// (views 0-1) alone, the focus views dropped. Composing them in comes once the log shows how the game renders them.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "games/game.h"
#include "log.h"
#include "xr.h"
#include "layer/layer.h"

namespace simqvfr::layer {

OfferedQuad offeredQuad;

namespace {

constexpr XrViewConfigurationType kQuad = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO;
constexpr XrViewConfigurationType kStereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

PFN_xrEnumerateViewConfigurations nextEnumerateConfigurations = nullptr;
PFN_xrGetViewConfigurationProperties nextConfigurationProperties = nullptr;
PFN_xrEnumerateEnvironmentBlendModes nextBlendModes = nullptr;

std::atomic<uint64_t> offeredLocates{0}, offeredFrames{0}, fourViewFrames{0}, foveatedLocates{0};
std::atomic<bool> loggedLocate{false}, loggedFoveatedSize{false}, loggedMask{false};

// The chained structures' types, for the log ("1000121001, ...": the game's own additions to a call).
std::string chain_types(const void* chain) {
    std::string out;
    for (auto* s = static_cast<const XrBaseInStructure*>(chain); s; s = s->next)
        out += (out.empty() ? "" : ", ") + std::to_string(static_cast<long long>(s->type));
    return out.empty() ? "none" : out;
}

// Whether `next` carries a structure of `type`, and its address.
const XrBaseInStructure* find_in_chain(const void* chain, XrStructureType type) {
    for (auto* s = static_cast<const XrBaseInStructure*>(chain); s; s = s->next)
        if (s->type == type)
            return s;
    return nullptr;
}

// The focus views' sizes against the eye the runtime recommends (views4_sizes: [experiment] periphery_scale,
// focus_density, focus_percent, focus_height_percent).
struct Sizes {
    double outer = 1, focusW = 0.4, focusH = 0.4;
};
Sizes sizes() {
    const Views4Sizes s = views4_sizes(live.ini.c_str(), experiment.focusFraction.load(), experiment.focus_y());
    return {s.outer, s.focus, s.focusHeight};
}

uint32_t scaled(uint32_t native, double scale, uint32_t max) {
    const auto v = static_cast<uint32_t>(std::lround(native * scale));
    return std::clamp(v, 64u, max ? std::max(64u, max) : UINT32_MAX);
}

// The focus box straight ahead in eye `e`'s view: focus_percent of its tangent extent each way, kept inside the eye
// (as views.cpp narrow does). Step 1 has no gaze: fixed foveation.
XrFovf focus_fov(const XrFovf& eye) {
    const auto narrow = [](float lo, float hi, double fraction, float& outLo, float& outHi) {
        const double tlo = std::tan(lo), thi = std::tan(hi);
        const double half = (thi - tlo) * fraction / 2;
        const double centre = std::clamp(0.0, tlo + half, thi - half);
        outLo = static_cast<float>(std::atan(centre - half));
        outHi = static_cast<float>(std::atan(centre + half));
    };
    XrFovf f = eye;
    narrow(eye.angleLeft, eye.angleRight, experiment.focusFraction.load(), f.angleLeft, f.angleRight);
    narrow(eye.angleDown, eye.angleUp, experiment.focus_y(), f.angleDown, f.angleUp);
    return f;
}

XrResult XRAPI_CALL quadEnumerateViewConfigurations(XrInstance instance, XrSystemId system, uint32_t capacity,
                                                    uint32_t* countOutput, XrViewConfigurationType* types) {
    if (!countOutput)
        return XR_ERROR_VALIDATION_FAILURE;
    uint32_t n = 0;
    XrResult r = nextEnumerateConfigurations(instance, system, 0, &n, nullptr);
    if (XR_FAILED(r))
        return r;
    std::vector<XrViewConfigurationType> list(n);
    if (n)
        r = nextEnumerateConfigurations(instance, system, n, &n, list.data());
    if (XR_FAILED(r))
        return r;
    list.resize(n);
    const bool had = std::find(list.begin(), list.end(), kQuad) != list.end();
    if (!had)
        list.insert(list.begin(), kQuad);  // first: the game's preferred configuration where it takes the first it knows
    *countOutput = static_cast<uint32_t>(list.size());
    if (capacity == 0)
        return XR_SUCCESS;
    if (capacity < list.size() || !types)
        return XR_ERROR_SIZE_INSUFFICIENT;
    std::copy(list.begin(), list.end(), types);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        logf("quad offer: the game asked the view configurations: %u from the runtime, PRIMARY_QUAD_VARJO %s", n,
             had ? "already among them" : "added first");
    return XR_SUCCESS;
}

XrResult XRAPI_CALL quadGetViewConfigurationProperties(XrInstance instance, XrSystemId system,
                                                       XrViewConfigurationType type,
                                                       XrViewConfigurationProperties* properties) {
    if (type != kQuad)
        return nextConfigurationProperties(instance, system, type, properties);
    const XrResult r = nextConfigurationProperties(instance, system, kStereo, properties);
    if (XR_SUCCEEDED(r) && properties)
        properties->viewConfigurationType = kQuad;
    return r;
}

XrResult XRAPI_CALL quadEnumerateEnvironmentBlendModes(XrInstance instance, XrSystemId system,
                                                       XrViewConfigurationType type, uint32_t capacity,
                                                       uint32_t* countOutput, XrEnvironmentBlendMode* modes) {
    return nextBlendModes(instance, system, type == kQuad ? kStereo : type, capacity, countOutput, modes);
}

XrResult XRAPI_CALL quadEnumerateViewConfigurationViews(XrInstance instance, XrSystemId system,
                                                        XrViewConfigurationType type, uint32_t capacity,
                                                        uint32_t* countOutput, XrViewConfigurationView* views) {
    if (type != kQuad)
        return layerEnumerateViewConfigurationViews(instance, system, type, capacity, countOutput, views);
    if (!countOutput)
        return XR_ERROR_VALIDATION_FAILURE;
    *countOutput = 4;
    if (capacity == 0)
        return XR_SUCCESS;
    if (capacity < 4 || !views)
        return XR_ERROR_SIZE_INSUFFICIENT;
    XrViewConfigurationView eyes[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t n = 0;
    const XrResult r = layerEnumerateViewConfigurationViews(instance, system, kStereo, 2, &n, eyes);
    if (XR_FAILED(r) || n < 2)
        return XR_FAILED(r) ? r : XR_ERROR_RUNTIME_FAILURE;
    // The game's foveated variant (XrFoveatedViewConfigurationViewVARJO on a view: the sizes with eye-tracked foveation
    // active): the same sizes here, logged.
    bool foveatedAsked = false, foveatedActive = false;
    for (uint32_t i = 0; i < 4; ++i)
        if (auto* f = reinterpret_cast<const XrFoveatedViewConfigurationViewVARJO*>(
                find_in_chain(views[i].next, XR_TYPE_FOVEATED_VIEW_CONFIGURATION_VIEW_VARJO))) {
            foveatedAsked = true;
            foveatedActive |= f->foveatedRenderingActive != XR_FALSE;
        }
    const Sizes s = sizes();
    for (uint32_t i = 0; i < 4; ++i) {
        const XrViewConfigurationView& eye = eyes[i % 2];
        void* chain = views[i].next;  // the game's chain stays its own
        const bool focus = i >= 2;
        views[i] = eye;
        views[i].next = chain;
        views[i].recommendedImageRectWidth = scaled(eye.recommendedImageRectWidth, focus ? s.focusW : s.outer,
                                                    eye.maxImageRectWidth);
        views[i].recommendedImageRectHeight = scaled(eye.recommendedImageRectHeight, focus ? s.focusH : s.outer,
                                                     eye.maxImageRectHeight);
    }
    offeredQuad.eyeW = views[0].recommendedImageRectWidth;
    offeredQuad.eyeH = views[0].recommendedImageRectHeight;
    offeredQuad.focusW = views[2].recommendedImageRectWidth;
    offeredQuad.focusH = views[2].recommendedImageRectHeight;
    if (!foveatedAsked || !loggedFoveatedSize.exchange(true))
        logf("quad offer: view sizes offered: views 0-1 (the eyes) %ux%u (periphery %.0f%% of the runtime's %ux%u), "
             "views 2-3 (focus) %ux%u (%.0f%% x %.0f%% of it: focus box %.0f%% x %.0f%%)%s",
             views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight, s.outer * 100,
             eyes[0].recommendedImageRectWidth, eyes[0].recommendedImageRectHeight, views[2].recommendedImageRectWidth,
             views[2].recommendedImageRectHeight, s.focusW * 100, s.focusH * 100,
             experiment.focusFraction.load() * 100, experiment.focus_y() * 100,
             !foveatedAsked  ? ""
             : foveatedActive ? "; the game asked the eye-tracked variant (XrFoveatedViewConfigurationViewVARJO active)"
                              : "; the game asked the fixed variant (XrFoveatedViewConfigurationViewVARJO inactive)");
    return XR_SUCCESS;
}

XrResult XRAPI_CALL quadBeginSession(XrSession session, const XrSessionBeginInfo* info) {
    if (!info || info->primaryViewConfigurationType != kQuad) {
        if (info)
            logf("quad offer: the game began a %s session (view configuration %d): its own stereo, nothing translated",
                 info->primaryViewConfigurationType == kStereo ? "stereo" : "non-quad", info->primaryViewConfigurationType);
        return layerBeginSession(session, info);
    }
    XrSessionBeginInfo stereo = *info;
    stereo.primaryViewConfigurationType = kStereo;
    const XrResult r = layerBeginSession(session, &stereo);
    offeredQuad.session = XR_SUCCEEDED(r);
    logf("quad offer: the game began a PRIMARY_QUAD_VARJO session (a stereo one below): result %d; chained: %s", r,
         chain_types(info->next).c_str());
    runtime_info(L"quad_offer_used", XR_SUCCEEDED(r) ? L"1" : L"0");
    return r;
}

XrResult XRAPI_CALL quadLocateViews(XrSession session, const XrViewLocateInfo* info, XrViewState* state,
                                    uint32_t capacity, uint32_t* countOutput, XrView* views) {
    if (!info || info->viewConfigurationType != kQuad)
        return layerLocateViews(session, info, state, capacity, countOutput, views);
    if (!countOutput)
        return XR_ERROR_VALIDATION_FAILURE;
    *countOutput = 4;
    if (capacity == 0)
        return XR_SUCCESS;
    if (capacity < 4 || !views)
        return XR_ERROR_SIZE_INSUFFICIENT;
    // The runtime's stereo locate, the game's foveated rendering request taken off (the runtime knows no quad session).
    const auto* foveated = reinterpret_cast<const XrViewLocateFoveatedRenderingVARJO*>(
        find_in_chain(info->next, XR_TYPE_VIEW_LOCATE_FOVEATED_RENDERING_VARJO));
    const bool gazeAsked = foveated && foveated->foveatedRenderingActive != XR_FALSE;
    XrViewLocateInfo stereo = *info;
    stereo.next = nullptr;
    stereo.viewConfigurationType = kStereo;
    XrView eyes[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    const XrResult r = layerLocateViews(session, &stereo, state, 2, &n, eyes);
    if (XR_FAILED(r))
        return r;
    for (uint32_t i = 0; i < 4; ++i) {
        void* chain = views[i].next;
        views[i] = eyes[i % 2];
        views[i].next = chain;
        if (i >= 2)
            views[i].fov = focus_fov(eyes[i - 2].fov);
    }
    const uint64_t c = ++offeredLocates;
    if (gazeAsked)
        ++foveatedLocates;
    if (!loggedLocate.exchange(true) || c % 5400 == 0)
        logf("quad offer: locate %llu: eyes %.4f/%.4f/%.4f/%.4f, focus views (fixed, straight ahead) %.4f/%.4f/%.4f/%.4f "
             "(angles left/right/up/down, left eye); the game asks eye-tracked foveation on %llu of %llu locates%s",
             static_cast<unsigned long long>(c), eyes[0].fov.angleLeft, eyes[0].fov.angleRight, eyes[0].fov.angleUp,
             eyes[0].fov.angleDown, views[2].fov.angleLeft, views[2].fov.angleRight, views[2].fov.angleUp,
             views[2].fov.angleDown, static_cast<unsigned long long>(foveatedLocates.load()),
             static_cast<unsigned long long>(c), c == 1 ? (" (chained: " + chain_types(info->next) + ")").c_str() : "");
    return XR_SUCCESS;
}

XrResult XRAPI_CALL quadGetVisibilityMaskKHR(XrSession session, XrViewConfigurationType type, uint32_t viewIndex,
                                             XrVisibilityMaskTypeKHR maskType, XrVisibilityMaskKHR* mask) {
    if (type != kQuad)
        return layerGetVisibilityMaskKHR(session, type, viewIndex, maskType, mask);
    if (viewIndex < 2)
        return layerGetVisibilityMaskKHR(session, kStereo, viewIndex, maskType, mask);
    if (!mask)
        return XR_ERROR_VALIDATION_FAILURE;
    mask->vertexCountOutput = 0;  // the focus views: nothing hidden
    mask->indexCountOutput = 0;
    if (!loggedMask.exchange(true))
        logf("quad offer: the game asked the visibility mask of focus view %u: none (nothing hidden)", viewIndex);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL quadEndFrame(XrSession session, const XrFrameEndInfo* info) {
    if (!info || !offeredQuad.session)
        return layerEndFrame(session, info);
    const uint64_t f = ++offeredFrames;
    std::vector<XrCompositionLayerProjection> projections;
    projections.reserve(info->layerCount);
    std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (!layers[i] || layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layers[i]);
        if (proj->viewCount != 4)
            continue;
        const uint64_t four = ++fourViewFrames;
        if (four == 1 || four % 5400 == 0) {
            std::string text;
            for (uint32_t v = 0; v < 4; ++v) {
                const XrSwapchainSubImage& s = proj->views[v].subImage;
                char one[200];
                std::snprintf(one, sizeof(one), "%sview %u: swapchain %p rect %d,%d %dx%d array %u, chained %s",
                              v ? "; " : "", v, static_cast<void*>(s.swapchain), s.imageRect.offset.x,
                              s.imageRect.offset.y, s.imageRect.extent.width, s.imageRect.extent.height,
                              s.imageArrayIndex, chain_types(proj->views[v].next).c_str());
                text += one;
            }
            logf("quad offer: frame %llu, the game's four views (%llu frames with four so far): %s; the focus views "
                 "dropped (step 1: the eyes alone go to the headset)",
                 static_cast<unsigned long long>(f), static_cast<unsigned long long>(four), text.c_str());
        }
        XrCompositionLayerProjection two = *proj;
        two.viewCount = 2;  // views 0-1, the eyes, as they are
        projections.push_back(two);
        layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
    }
    XrFrameEndInfo copy = *info;
    copy.layers = layers.data();
    return layerEndFrame(session, &copy);
}

}  // namespace

bool offered_quad_take(const games::GameInfo& g, bool runtimeOffers, const XrInstanceCreateInfo& info,
                       std::vector<const char*>& names) {
    names.assign(info.enabledExtensionNames, info.enabledExtensionNames + info.enabledExtensionCount);
    const auto it = std::find_if(names.begin(), names.end(),
                                 [](const char* n) { return n && std::strcmp(n, XR_VARJO_QUAD_VIEWS_EXTENSION_NAME) == 0; });
    const bool asked = it != names.end();
    offeredQuad.offered = g.features.quadViewsOffer;
    offeredQuad.active = false;
    if (!asked || !g.features.quadViewsOffer || runtimeOffers) {
        if (g.features.quadViewsOffer)
            logf("quad offer: %s", !asked        ? "the game didn't enable XR_VARJO_quad_views (offered by this launch's "
                                                   "manifest; the game's own quad views setting off, or a launch without "
                                                   "the offer)"
                                   : runtimeOffers ? "the game enabled XR_VARJO_quad_views and the runtime offers it: the "
                                                     "runtime's own, nothing translated"
                                                   : "");
        return false;
    }
    names.erase(it);  // the runtime doesn't offer it: this layer's alone
    offeredQuad.active = true;
    log_line("quad offer: the game enabled XR_VARJO_quad_views, which the runtime doesn't offer (or a layer between hides "
             "it): this layer runs its quad view session, a stereo one below");
    return true;
}

bool offered_quad_intercept(const char* name, PFN_xrVoidFunction* function) {
    if (!offeredQuad.active)
        return false;
#define SIMQVFR_QUAD(fn)                                                         \
    if (std::strcmp(name, "xr" #fn) == 0) {                                      \
        *function = reinterpret_cast<PFN_xrVoidFunction>(&quad##fn);             \
        return true;                                                             \
    }
    if (nextEnumerateConfigurations)
        SIMQVFR_QUAD(EnumerateViewConfigurations)
    if (nextConfigurationProperties)
        SIMQVFR_QUAD(GetViewConfigurationProperties)
    if (nextBlendModes)
        SIMQVFR_QUAD(EnumerateEnvironmentBlendModes)
    if (next.EndFrame) {
        SIMQVFR_QUAD(EnumerateViewConfigurationViews)
        SIMQVFR_QUAD(BeginSession)
        SIMQVFR_QUAD(LocateViews)
        SIMQVFR_QUAD(EndFrame)
        if (next.GetVisibilityMaskKHR)
            SIMQVFR_QUAD(GetVisibilityMaskKHR)
    }
#undef SIMQVFR_QUAD
    return false;
}

void offered_quad_install(XrInstance instance, PFN_xrGetInstanceProcAddr gipa) {
    if (!offeredQuad.active || !gipa)
        return;
    gipa(instance, "xrEnumerateViewConfigurations", reinterpret_cast<PFN_xrVoidFunction*>(&nextEnumerateConfigurations));
    gipa(instance, "xrGetViewConfigurationProperties", reinterpret_cast<PFN_xrVoidFunction*>(&nextConfigurationProperties));
    gipa(instance, "xrEnumerateEnvironmentBlendModes", reinterpret_cast<PFN_xrVoidFunction*>(&nextBlendModes));
    if (!nextEnumerateConfigurations || !nextConfigurationProperties || !nextBlendModes) {
        offeredQuad.active = false;
        log_line("quad offer: OFF, the runtime's view configuration calls not found (the game's quad view session would "
                 "fail)");
    }
}

void offered_quad_session_ended() {
    if (!offeredQuad.active)
        return;
    logf("quad offer: session ended: %llu locates (%llu asked eye-tracked foveation), %llu frames, %llu with four views",
         static_cast<unsigned long long>(offeredLocates.load()), static_cast<unsigned long long>(foveatedLocates.load()),
         static_cast<unsigned long long>(offeredFrames.load()), static_cast<unsigned long long>(fourViewFrames.load()));
    offeredQuad.session = false;
    offeredLocates = offeredFrames = fourViewFrames = foveatedLocates = 0;
    loggedLocate = loggedFoveatedSize = loggedMask = false;
}

}  // namespace simqvfr::layer
