// wmr fixed output ([experiment] wmr_fixed_output; quad/fixed_output.h): the projection layer goes out at exactly the
// runtime's recommended eye size from the game's first frame with layers, on our output chain every frame. Windows Mixed
// Reality shows any other size black and drops the session when the frames move from the game's chain to ours
// (recon: layer/wmr-output-size). The chain's size and the density cap are views4.cpp's (views4_output_chain,
// views4_output_density, views4_output_extent); this file holds ACE's frames without a composition and what
// views4_submit hands over for them.
#include <cstring>
#include <string>
#include <vector>

#include "log.h"
#include "layer/layer.h"

namespace simqvfr::layer {

void fixed_output_for_runtime(const std::string& runtimeName) {
    const bool wmr = runtime_is_wmr(runtimeName);
    const int setting = experiment.wmrFixedOutputSetting;
    const char* name = runtimeName.empty() ? "(unknown)" : runtimeName.c_str();
    // focus_layer submits the game's periphery at its own size: the two don't mix (on WMR focus_layer is already off
    // unless [experiment] focus_layer_wmr=1 kept it for a test).
    if (fixed_output_on(setting, wmr) && experiment.focusLayer) {
        experiment.fixedOutput = false;
        logf(
            "wmr fixed output: off for the runtime %s: focus_layer is on (it submits the game's periphery at its own "
            "size)",
            name);
        return;
    }
    experiment.fixedOutput = fixed_output_on(setting, wmr);
    if (experiment.fixedOutput)
        logf(
            "wmr fixed output: on for the runtime %s (%s): the output chain at the runtime's recommended eye size, "
            "every projection view the whole of it, the game's frames on our chain from its first",
            name, setting == 1 ? "[experiment] wmr_fixed_output=1" : "auto: Windows Mixed Reality");
    else
        logf("wmr fixed output: off for the runtime %s (%s)", name,
             setting == 0 ? "[experiment] wmr_fixed_output=0" : "auto: on for Windows Mixed Reality only");
}

bool fixed_output_upscale_eyes(const char* why) {
    if (!experiment.fixedOutput || !quad.outChain || quad.appAcquired >= quad.appImages.size()) return false;
    quad.fixedWhy = why;
    ID3D12Resource* app = quad.appImages[quad.appAcquired];
    const D3D12_RESOURCE_DESC ad = app->GetDesc();
    const uint32_t eyeW = quad.outDensity.eyeW ? quad.outDensity.eyeW : quad.nativeW;
    // (live periphery: the eyes as this image was drawn, packed at the live width, not ACE's launch-size rects)
    XrRect2Di rects[2] = {quad.fixedGameRect[0], quad.fixedGameRect[1]};
    if (quad.v4Tag.below())
        for (uint32_t v = 0; v < 2; ++v) {
            int32_t r[4];
            live_tag_rect(quad.v4Tag, v, r);
            rects[v] = {{r[0], r[1]}, {r[2], r[3]}};
        }
    const FixedUpscale u =
        fixed_output_upscale(static_cast<uint32_t>(ad.Width), ad.Height, rects, eyeW, quad.nativeW, quad.nativeH);
    uint32_t index = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded, as replay_compose's: timed out, our chain's last image goes out again (fixed_output_submit).
    if (acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, index,
                     "wmr fixed output: output image wait") != XR_SUCCESS)
        return false;
    if (index >= quad.outImages.size()) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        return false;
    }
    FocusImages* images = focus_images();
    if (images) images->gpu_scope(true);  // the layer's own GPU work (ACE's replay hooks skip it)
    const bool ok = quad.compositor.draw_scaled(app, quad.outImages[index], u.src, u.dst);
    if (images) images->gpu_scope(false);
    next.ReleaseSwapchainImage(quad.outChain, &release);
    if (!ok) return false;
    quad.v4Upscaled = true;
    std::memcpy(quad.fixedDrawn, u.from, sizeof(quad.fixedDrawn));
    if (quad.fixedUpscaled++ == 0)
        logf(
            "wmr fixed output: frame %llu: nothing composed (%s): ACE's eyes (%dx%d at %d,%d and %dx%d at %d,%d of its "
            "%llux%u image) enlarged into our chain at %ux%u per eye, submitted with ACE's own pose and FOV",
            static_cast<unsigned long long>(endFrames + 1), why, u.from[0].extent.width, u.from[0].extent.height,
            u.from[0].offset.x, u.from[0].offset.y, u.from[1].extent.width, u.from[1].extent.height, u.from[1].offset.x,
            u.from[1].offset.y, static_cast<unsigned long long>(ad.Width), ad.Height, quad.nativeW, quad.nativeH);
    return true;
}

static void fixed_output_sent(const XrCompositionLayerProjectionView* views) {
    for (int v = 0; v < 2; ++v) {
        quad.fixedLast[v] = views[v];
        quad.fixedLast[v].next = nullptr;
    }
    quad.fixedLastValid = true;
}

void fixed_output_composed(const XrCompositionLayerProjection* proj, const XrCompositionLayerProjectionView* views) {
    if (proj->viewCount < 2) return;
    quad.fixedGameRect[0] = proj->views[0].subImage.imageRect;
    quad.fixedGameRect[1] = proj->views[1].subImage.imageRect;
    fixed_output_sent(views);
}

bool fixed_output_submit(const XrCompositionLayerProjection* proj,
                         std::vector<XrCompositionLayerProjectionView>& views) {
    if (views.size() != 2) return false;
    // ACE's own rects this frame: the next frame without a composition enlarges these.
    const XrRect2Di aceRects[2] = {proj->views[0].subImage.imageRect, proj->views[1].subImage.imageRect};
    const uint32_t eyeW = quad.outDensity.eyeW ? quad.outDensity.eyeW : quad.nativeW;
    if (quad.v4Upscaled) {
        quad.v4Upscaled = false;
        static bool otherRectSaid = false;
        // (live periphery: the upscale drew the image's tag rects on purpose, not ACE's launch-size ones)
        const bool same = quad.v4Tag.below() || std::memcmp(aceRects, quad.fixedDrawn, sizeof(aceRects)) == 0;
        if (!same && !otherRectSaid) {
            otherRectSaid = true;
            logf(
                "wmr fixed output: frame %llu: ACE submitted eye 0 rect %d,%d %dx%d, the upscale drew %d,%d %dx%d (its "
                "last rects, or its image's halves at first): this frame's picture may be off by that",
                static_cast<unsigned long long>(endFrames), aceRects[0].offset.x, aceRects[0].offset.y,
                aceRects[0].extent.width, aceRects[0].extent.height, quad.fixedDrawn[0].offset.x,
                quad.fixedDrawn[0].offset.y, quad.fixedDrawn[0].extent.width, quad.fixedDrawn[0].extent.height);
        }
        for (uint32_t v = 0; v < 2; ++v) {
            views[v].next = nullptr;  // depth info would describe ACE's image
            views[v].subImage.swapchain = quad.outChain;
            views[v].subImage.imageRect = fixed_output_rect(v, eyeW, false, quad.nativeW, quad.nativeH);
            views[v].subImage.imageArrayIndex = 0;
        }
        std::memcpy(quad.fixedGameRect, aceRects, sizeof(aceRects));
        fixed_output_sent(views.data());
        return true;
    }
    std::memcpy(quad.fixedGameRect, aceRects, sizeof(aceRects));
    if (quad.fixedLastValid) {
        // Nothing drawn into our chain this frame (an image wait timed out, a failed pass): its last image again, with
        // the pose and FOV it was drawn for, so the runtime reprojects it; never ACE's chain.
        views[0] = quad.fixedLast[0];
        views[1] = quad.fixedLast[1];
        if (quad.fixedResubmitted++ == 0)
            logf(
                "wmr fixed output: frame %llu: nothing drawn into our chain this frame (%s): its last image again, "
                "with its own pose and FOV",
                static_cast<unsigned long long>(endFrames), quad.fixedWhy ? quad.fixedWhy : "a wait or pass failed");
        return true;
    }
    if (quad.fixedGameChain++ == 0)
        logf("wmr fixed output: frame %llu: ACE's own chain goes out (%dx%d per eye): nothing of ours drawn yet (%s)",
             static_cast<unsigned long long>(endFrames), aceRects[0].extent.width, aceRects[0].extent.height,
             quad.fixedWhy ? quad.fixedWhy : "the first upscale failed");
    return false;
}

void fixed_output_reset() {
    if (quad.fixedUpscaled || quad.fixedResubmitted || quad.fixedGameChain)
        logf(
            "wmr fixed output: this chain's frames: %llu with ACE's eyes enlarged (nothing composed), %llu with our "
            "chain's last image again, %llu on ACE's own chain",
            static_cast<unsigned long long>(quad.fixedUpscaled), static_cast<unsigned long long>(quad.fixedResubmitted),
            static_cast<unsigned long long>(quad.fixedGameChain));
    quad.v4Upscaled = quad.fixedLastValid = false;
    std::memset(quad.fixedGameRect, 0, sizeof(quad.fixedGameRect));
    std::memset(quad.fixedDrawn, 0, sizeof(quad.fixedDrawn));
    quad.fixedWhy = nullptr;
    quad.fixedUpscaled = quad.fixedResubmitted = quad.fixedGameChain = 0;
}

}  // namespace simqvfr::layer
