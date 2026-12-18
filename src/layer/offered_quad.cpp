// Quad views offered to the game (GameFeatures::quadViewsOffer: ACE since 0.10, which renders quad views itself when the
// runtime offers XR_VARJO_quad_views) on a runtime that doesn't offer them (Pimax's, SteamVR's, ...). The launcher lists
// the extension in this launch's layer manifest (launch_plan.cpp write_run_folder), so the game sees it; the layer takes
// it off the instance before the runtime sees it, and translates at its top edge: the game runs a PRIMARY_QUAD_VARJO
// session of four views (0-1 the eyes, 2-3 the focus views), the rest of this layer and the runtime a stereo one.
//
// The focus views (2-3) are placed by this layer: the focus box ([experiment] focus_percent, focus_height_percent) on the
// gaze ([quad] gaze, its offsets, the dead-zone), else straight ahead, whatever the game's own eye-tracking setting. At
// xrEndFrame the game's four views (ACE: one image, the four side by side) are composed into this layer's own stereo
// swapchain by the quad compositor (feather, corners, shape, outline, sharpening, colour: the live settings) and that
// goes to the runtime as the eyes. Anything missing (no D3D12 image, the compositor or the output chain failing): the
// game's eyes (views 0-1) go out alone, as a diagnostic build did.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include <map>

#include <d3d12.h>

#include "games/game.h"
#include "quad/compositor.h"
#include "quad/focus_converge.h"
#include "quad/focus_offset.h"
#include "quad/focus_turn.h"
#include "quad/output_density.h"
#include "log.h"
#include "xr.h"
#include "layer/layer.h"
#include "layer/views4_internal.h"

namespace simqvfr::layer {

OfferedQuad offeredQuad;

namespace {

constexpr XrViewConfigurationType kQuad = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO;
constexpr XrViewConfigurationType kStereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

PFN_xrEnumerateViewConfigurations nextEnumerateConfigurations = nullptr;
PFN_xrGetViewConfigurationProperties nextConfigurationProperties = nullptr;
PFN_xrEnumerateEnvironmentBlendModes nextBlendModes = nullptr;

std::atomic<uint64_t> offeredLocates{0}, offeredFrames{0}, fourViewFrames{0}, foveatedLocates{0}, gazeLocates{0};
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

// The focus box in an eye's view (tangents left, right, up, down): focus_percent x focus_height_percent of the eye's
// tangent extent, centred on (tx, ty) and kept inside the eye.
void focus_box(const XrFovf& eye, double tx, double ty, float (&box)[4]) {
    float tan[4];
    fov_tangents(eye, tan);
    double hw, hh;
    focus_extents(tan, experiment.focusFraction.load(), experiment.focus_y(), hw, hh);
    const double cx = std::clamp(tx, tan[0] + hw, std::max(tan[0] + hw, tan[1] - hw));
    const double cy = std::clamp(ty, tan[3] + hh, std::max(tan[3] + hh, tan[2] - hh));
    box[0] = static_cast<float>(cx - hw);
    box[1] = static_cast<float>(cx + hw);
    box[2] = static_cast<float>(cy + hh);
    box[3] = static_cast<float>(cy - hh);
}

// ---- The game's swapchains (the four-view image the compositor reads) ----------------------------------------------

struct Chain {
    int64_t format = 0;
    uint32_t width = 0, height = 0, arraySize = 1, samples = 1;
    std::vector<ID3D12Resource*> images;
    uint32_t acquired = UINT32_MAX;  // the last image the game acquired
};
std::mutex chainsMutex;
std::map<XrSwapchain, Chain> chains;

// ---- The composition --------------------------------------------------------------------------------------------

struct Composer {
    std::mutex mutex;
    bool failed = false;     // gave up for the session: the game's eyes go out alone
    bool ready = false;
    QuadCompositor compositor;
    int64_t format = 0;
    XrSwapchain out = XR_NULL_HANDLE;
    uint32_t eyeW = 0, eyeH = 0;
    std::vector<ID3D12Resource*> outImages;
    PendingImage pending;
    uint64_t composed = 0, skipped = 0;
} composer;

void composer_fail(const char* why) {
    composer.failed = true;
    logf("quad offer: composition OFF for this session (%s): the game's eyes go out alone, the focus views dropped", why);
}

// The output chain and the compositor, at the first frame (under composer.mutex).
bool composer_start(XrSession session, const Chain& source) {
    if (composer.ready || composer.failed)
        return composer.ready;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    {
        std::lock_guard guard(quad.mutex);
        device = quad.device;
        queue = quad.queue;
        // Both eyes side by side within the runtime's largest image; with wmr fixed output each within its largest
        // view, the pair within its largest swapchain image (quad/output_density.h).
        composer.eyeW = output_composer_eye_width(quad.nativeW, quad.maxW, quad.maxSwapW, experiment.fixedOutput);
        composer.eyeH = output_composer_eye_height(quad.nativeH, quad.maxH, quad.maxSwapH, experiment.fixedOutput);
    }
    if (!device || !queue) {
        composer_fail("not a D3D12 session");
        return false;
    }
    if (!composer.eyeW || !composer.eyeH) {
        composer_fail("the runtime's eye size unknown");
        return false;
    }
    if (source.arraySize != 1 || source.samples != 1) {
        composer_fail("the game's image is an array or multisampled");
        return false;
    }
    if (!composer.compositor.initialize(device, queue, static_cast<DXGI_FORMAT>(source.format))) {
        composer_fail("the compositor didn't start");
        return false;
    }
    XrSwapchainCreateInfo out{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    out.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    out.format = source.format;
    out.sampleCount = 1;
    out.width = 2 * composer.eyeW;
    out.height = composer.eyeH;
    out.faceCount = 1;
    out.arraySize = 1;
    out.mipCount = 1;
    XrResult r = next.CreateSwapchain(session, &out, &composer.out);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(composer.out, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(composer.out, count, &count,
                                          reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("quad offer: the output swapchain %ux%u failed (%d)", out.width, out.height, r);
        composer_fail("no output swapchain");
        return false;
    }
    composer.format = source.format;
    for (const auto& image : images)
        composer.outImages.push_back(image.texture);
    composer.ready = true;
    logf("quad offer: composing: the game's %ux%u image (format %lld) -> output %ux%u (%u images, the runtime's eye "
         "%ux%u each), feather %.0f%%, sharpening %d%%",
         source.width, source.height, static_cast<long long>(source.format), out.width, out.height, count, composer.eyeW,
         composer.eyeH, experiment.feather * 100, experiment.sharpen.load());
    return true;
}

// The four views composed into the output's next image; `two` gets the eyes as the runtime takes them (the output,
// each eye's half, the game's pose and FOV for views 0-1). False: nothing composed (the caller sends the game's eyes).
bool compose(XrSession session, const XrCompositionLayerProjection& proj, XrCompositionLayerProjectionView (&two)[2]) {
    const XrSwapchain chain = proj.views[0].subImage.swapchain;
    for (uint32_t v = 1; v < 4; ++v)
        if (proj.views[v].subImage.swapchain != chain || proj.views[v].subImage.imageArrayIndex != 0)
            return false;  // (logged once by the caller's first-frame line: each view's swapchain and array index)
    Chain source;
    {
        std::lock_guard guard(chainsMutex);
        const auto it = chains.find(chain);
        if (it == chains.end() || it->second.acquired >= it->second.images.size())
            return false;
        source = it->second;
    }
    std::lock_guard guard(composer.mutex);
    if (!composer_start(session, source))
        return false;
    ID3D12Resource* image = source.images[source.acquired];
    if (!image || !source.width || !source.height)
        return false;
    Views4Frame frame{};
    for (int e = 0; e < 2; ++e) {
        fov_tangents(proj.views[e].fov, frame.outerTan[e]);
        fov_tangents(proj.views[e + 2].fov, frame.focusTan[e]);
        // The focus view's camera against its eye's (the same pose as located: none).
        frame.turn[e] = qmul(qconj(proj.views[e].pose.orientation), proj.views[e + 2].pose.orientation);
    }
    const auto sourceRect = [&](int view, float (&uv)[4]) {
        const XrRect2Di& r = proj.views[view].subImage.imageRect;
        uv[0] = static_cast<float>(r.offset.x) / static_cast<float>(source.width);
        uv[1] = static_cast<float>(r.offset.y) / static_cast<float>(source.height);
        uv[2] = static_cast<float>(r.extent.width) / static_cast<float>(source.width);
        uv[3] = static_cast<float>(r.extent.height) / static_cast<float>(source.height);
    };
    EyeComposition eyes[2] = {};
    for (int e = 0; e < 2; ++e)
        views4_eye(frame, e, sourceRect, eyes[e]);
    uint32_t index = 0;
    const XrResult waited = acquire_wait(composer.out, composer.pending, kImageWaitNs, kImageWaitTries, index,
                                         "quad offer: output image wait");
    if (waited != XR_SUCCESS) {
        ++composer.skipped;
        if (waited != XR_TIMEOUT_EXPIRED)
            composer_fail("the output image's acquire failed");
        return false;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const bool ok = index < composer.outImages.size() && composer.compositor.capture_outer(image) &&
                    composer.compositor.compose(image, composer.outImages[index], eyes);
    next.ReleaseSwapchainImage(composer.out, &release);
    if (!ok) {
        composer_fail("the compositor's draw failed");
        return false;
    }
    for (int e = 0; e < 2; ++e) {
        two[e] = proj.views[e];
        two[e].next = nullptr;  // (the game's depth, for its own image's rects: not this one's)
        two[e].subImage.swapchain = composer.out;
        two[e].subImage.imageRect = {{static_cast<int32_t>(e * composer.eyeW), 0},
                                     {static_cast<int32_t>(composer.eyeW), static_cast<int32_t>(composer.eyeH)}};
        two[e].subImage.imageArrayIndex = 0;
    }
    const uint64_t n = ++composer.composed;
    if (n == 1 || n % 5400 == 0)
        logf("quad offer: composed %llu frames (%llu skipped on a busy output image); left eye's focus box %.3f/%.3f/%.3f/"
             "%.3f of its %.3f/%.3f/%.3f/%.3f (tangents left/right/up/down), source rects x %d / %d",
             static_cast<unsigned long long>(n), static_cast<unsigned long long>(composer.skipped), eyes[0].focusTan[0],
             eyes[0].focusTan[1], eyes[0].focusTan[2], eyes[0].focusTan[3], eyes[0].outerTan[0], eyes[0].outerTan[1],
             eyes[0].outerTan[2], eyes[0].outerTan[3], proj.views[0].subImage.imageRect.offset.x,
             proj.views[2].subImage.imageRect.offset.x);
    return true;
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
    // The eyes come equal from the stereo offer; scaled within the smaller of their maxima so each pair stays equal.
    const OfferSize max0 = offer_rect_limit(eyes[0].maxImageRectWidth, eyes[0].maxImageRectHeight);
    const OfferSize max1 = offer_rect_limit(eyes[1].maxImageRectWidth, eyes[1].maxImageRectHeight);
    const uint32_t pairMaxW = std::min(max0.w, max1.w), pairMaxH = std::min(max0.h, max1.h);
    for (uint32_t i = 0; i < 4; ++i) {
        const XrViewConfigurationView& eye = eyes[i % 2];
        void* chain = views[i].next;  // the game's chain stays its own
        const bool focus = i >= 2;
        views[i] = eye;
        views[i].next = chain;
        views[i].recommendedImageRectWidth =
            scaled(eye.recommendedImageRectWidth, focus ? s.focusW : s.outer, pairMaxW);
        views[i].recommendedImageRectHeight =
            scaled(eye.recommendedImageRectHeight, focus ? s.focusH : s.outer, pairMaxH);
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
    // The gaze (the eye gaze extension, held by the dead-zone), else straight ahead; the offsets on top.
    XrVector3f direction{0, 0, -1};
    bool gazing = false;
    if (experiment.gaze) {
        gazing = gaze_now(session, info->space, info->displayTime, direction);
        const XrQuaternionf ori[2] = {eyes[0].pose.orientation, eyes[1].pose.orientation};
        steady_gaze(gazing, direction, eyes_middle(ori));
    }
    for (uint32_t i = 0; i < 4; ++i) {
        void* chain = views[i].next;
        views[i] = eyes[i % 2];
        views[i].next = chain;
        if (i < 2)
            continue;
        float t[2] = {0, 0};
        const XrVector3f d = rotate(qconj(eyes[i - 2].pose.orientation), direction);
        if (gazing && d.z < -0.1f) {
            t[0] = d.x / -d.z;
            t[1] = d.y / -d.z;
        }
        offset_tan(t, gazing ? experiment.gazeOffsetX.load() : experiment.fixedOffsetX.load(),
                   gazing ? experiment.gazeOffsetY.load() : experiment.fixedOffsetY.load());
        float box[4];
        focus_box(eyes[i - 2].fov, t[0], t[1], box);
        views[i].fov = tangents_fov(box);
    }
    if (gazing)
        ++gazeLocates;
    const uint64_t c = ++offeredLocates;
    if (gazeAsked)
        ++foveatedLocates;
    if (!loggedLocate.exchange(true) || c % 5400 == 0)
        logf("quad offer: locate %llu: eyes %.4f/%.4f/%.4f/%.4f, focus views %.4f/%.4f/%.4f/%.4f "
             "(angles left/right/up/down, left eye); on the gaze on %llu of %llu locates ([quad] gaze=%d); the game asks "
             "eye-tracked foveation on %llu of them%s",
             static_cast<unsigned long long>(c), eyes[0].fov.angleLeft, eyes[0].fov.angleRight, eyes[0].fov.angleUp,
             eyes[0].fov.angleDown, views[2].fov.angleLeft, views[2].fov.angleRight, views[2].fov.angleUp,
             views[2].fov.angleDown, static_cast<unsigned long long>(gazeLocates.load()),
             static_cast<unsigned long long>(c), experiment.gaze ? 1 : 0,
             static_cast<unsigned long long>(foveatedLocates.load()),
             c == 1 ? (" (chained: " + chain_types(info->next) + ")").c_str() : "");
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
    std::vector<std::array<XrCompositionLayerProjectionView, 2>> eyeViews;
    projections.reserve(info->layerCount);
    eyeViews.reserve(info->layerCount);
    std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (!layers[i] || layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layers[i]);
        if (proj->viewCount != 4 || !proj->views)
            continue;
        const uint64_t four = ++fourViewFrames;
        XrCompositionLayerProjectionView two[2];
        const bool composed = compose(session, *proj, two);
        if (four == 1 || four % 5400 == 0) {
            std::string text;
            for (uint32_t v = 0; v < 4; ++v) {
                const XrSwapchainSubImage& sub = proj->views[v].subImage;
                char one[200];
                std::snprintf(one, sizeof(one), "%sview %u: swapchain %p rect %d,%d %dx%d array %u, chained %s",
                              v ? "; " : "", v, static_cast<void*>(sub.swapchain), sub.imageRect.offset.x,
                              sub.imageRect.offset.y, sub.imageRect.extent.width, sub.imageRect.extent.height,
                              sub.imageArrayIndex, chain_types(proj->views[v].next).c_str());
                text += one;
            }
            logf("quad offer: frame %llu, the game's four views (%llu frames with four so far): %s; %s",
                 static_cast<unsigned long long>(f), static_cast<unsigned long long>(four), text.c_str(),
                 composed ? "composed into the eyes" : "NOT composed this frame: the game's eyes alone go to the headset");
        }
        XrCompositionLayerProjection out = *proj;
        out.viewCount = 2;  // composed: this layer's eyes; else views 0-1, the game's eyes, as they are
        if (composed) {
            eyeViews.push_back({two[0], two[1]});
            out.views = eyeViews.back().data();
        }
        projections.push_back(out);
        layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
    }
    XrFrameEndInfo copy = *info;
    copy.layers = layers.data();
    return layerEndFrame(session, &copy);
}

XrResult XRAPI_CALL quadCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    const XrResult r = layerCreateSwapchain(session, info, swapchain);
    if (XR_SUCCEEDED(r) && info && swapchain) {
        std::lock_guard guard(chainsMutex);
        Chain& c = chains[*swapchain];
        c.format = info->format;
        c.width = info->width;
        c.height = info->height;
        c.arraySize = info->arraySize;
        c.samples = info->sampleCount;
    }
    return r;
}

XrResult XRAPI_CALL quadEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t capacity, uint32_t* countOutput,
                                                 XrSwapchainImageBaseHeader* images) {
    const XrResult r = layerEnumerateSwapchainImages(swapchain, capacity, countOutput, images);
    if (XR_SUCCEEDED(r) && images && capacity && countOutput && images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR) {
        std::lock_guard guard(chainsMutex);
        const auto it = chains.find(swapchain);
        if (it != chains.end()) {
            const auto* d3d12 = reinterpret_cast<const XrSwapchainImageD3D12KHR*>(images);
            it->second.images.assign(capacity, nullptr);
            for (uint32_t i = 0; i < std::min(capacity, *countOutput); ++i)
                it->second.images[i] = d3d12[i].texture;
            it->second.images.resize(std::min(capacity, *countOutput));
        }
    }
    return r;
}

XrResult XRAPI_CALL quadAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info,
                                              uint32_t* index) {
    const XrResult r = layerAcquireSwapchainImage(swapchain, info, index);
    if (XR_SUCCEEDED(r) && index) {
        std::lock_guard guard(chainsMutex);
        const auto it = chains.find(swapchain);
        if (it != chains.end())
            it->second.acquired = *index;
    }
    return r;
}

XrResult XRAPI_CALL quadDestroySwapchain(XrSwapchain swapchain) {
    {
        std::lock_guard guard(chainsMutex);
        chains.erase(swapchain);
    }
    return layerDestroySwapchain(swapchain);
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
        SIMQVFR_QUAD(CreateSwapchain)
        SIMQVFR_QUAD(EnumerateSwapchainImages)
        SIMQVFR_QUAD(AcquireSwapchainImage)
        SIMQVFR_QUAD(DestroySwapchain)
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
    {
        std::lock_guard guard(composer.mutex);
        logf("quad offer: composed %llu frames, %llu skipped on a busy output image%s",
             static_cast<unsigned long long>(composer.composed), static_cast<unsigned long long>(composer.skipped),
             composer.failed ? " (composition was turned off: see its line above)" : "");
        if (composer.out && next.DestroySwapchain)
            next.DestroySwapchain(composer.out);
        composer.compositor.shutdown();
        composer.out = XR_NULL_HANDLE;
        composer.outImages.clear();
        composer.pending = {};
        composer.ready = composer.failed = false;
        composer.composed = composer.skipped = 0;
    }
    offeredQuad.session = false;
    offeredLocates = offeredFrames = fourViewFrames = foveatedLocates = gazeLocates = 0;
    loggedLocate = loggedFoveatedSize = loggedMask = false;
}

}  // namespace simqvfr::layer
