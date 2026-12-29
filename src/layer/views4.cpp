// views4: composing the game's four views into the eyes' images, on D3D12 (D3D11: views4_d3d11.cpp), and submitting them.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

#include <dxgi1_4.h>

#include "engine/context_hooks.h"
#include "games/adapter.h"
#include "log.h"
#include "probe/d3d11_compose_timer.h"
#include "probe/d3d11_capture.h"
#include "probe/gpu_frame_timer.h"
#include "quad/compositor.h"
#include "quad/even_rect.h"
#include "quad/focus_shape.h"
#include "quad/focus_quad.h"
#include "quad/focus_turn.h"
#include "quad/helmet.h"
#include "quad/native_quad.h"
#include "quad/output_density.h"
#include "quad/report_images.h"
#include "xr.h"
#include "dev_build.h"
#include "engine/d3d12_multiview.h"
#include "layer/layer.h"
#include "layer/frame_threads.h"
#include "layer/mirror.h"
#include "layer/views4_internal.h"

namespace simqvfr::layer {

// The composed eyes' size in the output (under quad.mutex), from the top left of each eye's half: the native eye at
// this frame's output scale (quad/output_density.h), or with the FOV crop its kept share (the same density over the
// cropped FOV). The crop ACE located its views with, so a live change follows ACE's frames (at most a frame apart).
XrExtent2Di views4_output_extent(const OutputDensity& d) {
    // wmr fixed output: always the whole recommended eye (with the FOV crop, the cropped FOV over all of it).
    if (experiment.fixedOutput && quad.nativeW && quad.nativeH)
        return {static_cast<int32_t>(quad.nativeW), static_cast<int32_t>(quad.nativeH)};
    const double scale = std::max(1.0, d.scale);
    return {output_density_pixels(quad.nativeW, scale, quad.v4Crop.kept_width(), d.eyeW),
            output_density_pixels(quad.nativeH, scale, quad.v4Crop.kept_height(), d.eyeH)};
}

void views4_output_chain(OutputDensity& d, bool slicesAllowed) {
    // The launch focus density: the focus views' size against the native eye over the box's share of the FOV.
    const Views4Layout& launch = experiment.views4Layout;
    double density = 1;
    if (experiment.focusFraction > 0)
        density = std::max(density, launch.focus / experiment.focusFraction);
    if (experiment.focus_y() > 0)
        density = std::max(density, launch.focusHeight / experiment.focus_y());
    // wmr fixed output: the cap at the native eye, whatever the focus views' density.
    const OutputChainSize s =
        output_chain_size(quad.nativeW, quad.nativeH, quad.maxW, quad.maxH,
                          experiment.outputDensityMax.load(std::memory_order_relaxed), d.vramCap, density, d.target,
                          slicesAllowed, experiment.fixedOutput);
    d.slices = s.slices;
    d.cap = s.cap;
    d.chainScale = s.chainScale;
    d.eyeW = s.eyeW;
    d.eyeH = s.eyeH;
    const FixedOutputChain fixed =
        fixed_output_chain(quad.nativeW, quad.nativeH, quad.maxSwapW, quad.maxSwapH, slicesAllowed);
    const bool fixedEye = experiment.fixedOutput && fixed.eyeW && fixed.eyeH;
    if (fixedEye) {  // exactly the recommended eye, never cut to a cap
        d.eyeW = fixed.eyeW;
        d.eyeH = fixed.eyeH;
        d.slices = fixed.slices;
    }
    if (d.wanted <= 0)  // the first chain: the launch density until a composition measures it
        d.target = output_density_next(s.want, 1, d.cap);
    d.scale = std::min(d.target, d.chainScale);
    logf(
        "output size: eye %ux%u (%.0f%% of the native %ux%u), chain %ux%u%s; %s (the runtime's largest image %ux%u, "
        "largest swapchain image %ux%u)",
        d.eyeW, d.eyeH, d.chainScale * 100, quad.nativeW, quad.nativeH, d.slices ? d.eyeW : 2 * d.eyeW, d.eyeH,
        d.slices ? " x 2 slices" : " side by side",
        fixedEye ? "wmr fixed output: the recommended eye, not capped"
        : s.slices ? "each eye at most the runtime's largest image (a slice each)"
                   : "each eye at most half the runtime's largest image (both side by side)",
        quad.maxW, quad.maxH, quad.maxSwapW, quad.maxSwapH);
    if (experiment.fixedOutput)
        logf(
            "wmr fixed output: the output at the runtime's recommended %ux%u per eye from the first frame, the same "
            "every frame (Windows Mixed Reality shows a smaller or changing projection view black); the focus views "
            "still rendered at %.0f%%%s",
            quad.nativeW, quad.nativeH, density * 100,
            fixed.fits ? "" : " (that chain is larger than the runtime's largest swapchain image: it may be refused)");
}

void views4_output_density(OutputDensity& d, const char* who) {
    d.cap = output_density_cap(quad.nativeW, quad.nativeH, quad.maxW, quad.maxH,
                               experiment.outputDensityMax.load(std::memory_order_relaxed), d.slices);
    if (d.vramCap >= 1)
        d.cap = std::min(d.cap, d.vramCap);
    if (experiment.fixedOutput) d.cap = 1;  // wmr fixed output (views4_output_chain)
    d.wanted = d.wanting;
    d.wanting = 0;
    if (d.wanted > 0)
        d.target = output_density_next(d.wanted, d.target, d.cap);
    else
        d.target = std::min(d.target, d.cap);
    d.scale = std::min(d.target, d.chainScale);
    if (std::abs(d.scale - d.logged) > 1e-6) {
        logf("%s: output %.0f%% of the native eye (%ux%u per eye of a %ux%u chain eye; the focus views at %.2f texels "
             "per native pixel, up to %.0f%%)%s",
             who, d.scale * 100, output_density_pixels(quad.nativeW, d.scale, 1, d.eyeW),
             output_density_pixels(quad.nativeH, d.scale, 1, d.eyeH), d.eyeW, d.eyeH, d.wanted, d.cap * 100,
             d.target > d.chainScale + 1e-9 ? " (more wanted than its chain holds)" : "");
        d.logged = d.scale;
    }
}

namespace {

// views4: ACE's eye image holds the outer views as views 0-1 and the focus views as views 2-3 of the
// layout (the focus cameras: focus_percent of each eye's tangent extent around its forward axis). Composes
// both eyes into the output chain at native size, on ACE's queue, before ACE releases the image.
void views4_compose() {
    quad.v4Composed = false;
    // What this frame's views were rendered with (ACE's own eye projections, the focus boxes and
    // turns, views4.h); before the first focus cameras are filled, the located FOV, unturned.
    // Taken before anything can skip this frame: a frame filled but not taken would leave every later
    // composition a frame behind, its focus placed by an older gaze (focus lagging the eyes).
    Views4Frame frame{};
    const bool recorded = game->qvfr_take_frame(frame);
    if (!quad.outChain || quad.appAcquired >= quad.appImages.size() || !quad.v4FovValid)
        return;
    if (!recorded)
        frame = views4_unrecorded_frame(quad.v4Fov);
    ID3D12Resource* app = quad.appImages[quad.appAcquired];
    EyeComposition eyes[2] = {};
    const HelmetSettings& helmet = helmetSettings;
    V4Helmet helmetFrame = views4_helmet_start(helmet);
    // Outer source = view e, focus source = view e + 2, wherever the layout puts them, at the sizes this frame was
    // rendered with (live resolution); launch sizes until the first record.
    const Views4Layout layout = views4_with_live(experiment.views4Layout, frame.live, frame.width, frame.height);
    const int w = static_cast<int>(quad.appW), h = static_cast<int>(quad.appH);
    const auto source = [&](int view, float (&uv)[4]) { views4_source(layout, view, false, w, h, {0, 0}, w, h, uv); };
    for (int e = 0; e < 2; ++e) {
        views4_eye(frame, e, source, eyes[e]);
        views4_helmet_eye(helmet, helmetFrame, e, eyes[e], quad.v4SubmitFov[e], quad.v4Extent[e], quad.outDensity,
                          static_cast<double>(eyes[e].focusSource[2]) * w);
    }
    views4_output_density(quad.outDensity, "views4");
    if (helmet.on)
        log_helmet_light();
    uint32_t outIndex = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded (inside ACE's xrReleaseSwapchainImage, under quad.mutex): timed out, ACE's own eyes go out this frame and
    // the image, still acquired, is waited on again at the next.
    const XrResult waited =
        acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex, "views4: output image wait");
    if (waited != XR_SUCCESS) {
        quad_fail(waited == XR_TIMEOUT_EXPIRED ? "views4 output wait timed out" : "views4 output acquire failed");
        return;
    }
    if (outIndex >= quad.outImages.size()) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        quad_fail("views4 output acquire failed");
        return;
    }
    ID3D12Resource* out = quad.outImages[outIndex];
    bool ok = quad.compositor.capture_outer(app) && quad.compositor.compose(app, out, eyes);
    if (ok && quad_capture_due())
        views4_capture(app, out);
    next.ReleaseSwapchainImage(quad.outChain, &release);
    if (!ok) {
        quad_fail("views4 compose failed");
        return;
    }
    quad.v4Composed = true;
    views4_helmet_layer(helmet, helmetFrame, eyes, nullptr);
    if (quad.composed++ == 0)
        logf("views4: first composed frame: eye 0 outer tangents %.3f/%.3f/%.3f/%.3f, focus +-%.3f x +-%.3f, output "
             "%ux%u per eye",
             eyes[0].outerTan[0], eyes[0].outerTan[1], eyes[0].outerTan[2], eyes[0].outerTan[3], eyes[0].focusTan[1],
             eyes[0].focusTan[2], quad.v4Extent[0].width, quad.v4Extent[0].height);
}

// Frame generation (layer/framegen_d3d12/bridge.cpp): output image `index`'s eyes as composed, and that it is the last.
void framegen_record(uint32_t index, const EyeComposition (&eyes)[2]) {
    if (quad.fgEyes.size() < quad.outImages.size())
        quad.fgEyes.resize(quad.outImages.size());
    if (index >= quad.fgEyes.size())
        return;
    Quad::FgEyes& r = quad.fgEyes[index];
    for (int e = 0; e < 2; ++e) {
        std::memcpy(r.outerTan[e], eyes[e].outerTan, sizeof(r.outerTan[e]));
        std::memcpy(r.focusTan[e], eyes[e].focusTan, sizeof(r.focusTan[e]));
        std::memcpy(r.rotation[e], eyes[e].rotation, sizeof(r.rotation[e]));
    }
    r.feather = eyes[0].feather;
    r.focus = eyes[0].focusTan[1] > eyes[0].focusTan[0];
    quad.fgLast = index;
}

// focus_layer on ACE's API path (under quad.mutex, in ACE's xrReleaseSwapchainImage): each eye's focus view drawn
// texel for texel into the focus chain (FocusLayerPS, the feather in alpha per focus_layer_alpha), the periphery left in
// ACE's own image (its live region), nothing composed at native size. True: this frame goes out as two layers
// (views4_submit); false: composed as without focus_layer (the chain not made yet, the helmet on, a failure).
bool replay_focus_layer(FocusImages* images, ID3D12Resource* focusImage, D3D12_RESOURCE_STATES focusState,
                        const EyeComposition (&eyes)[2], float eyeX, float eyeY) {
    if (!experiment.focusLayer || quad.focusFailed)
        return false;
    if (eyes[0].helmet > 0 || eyes[1].helmet > 0) {
        if (!quad.layerHelmetLogged) {
            quad.layerHelmetLogged = true;
            log_line("views4 d3d12: focus_layer: the helmet is on: composed as without focus_layer while it is");
        }
        return false;
    }
    const D3D12_RESOURCE_DESC fd = focusImage->GetDesc();
    const uint32_t fw = static_cast<uint32_t>(fd.Width / 2), fh = fd.Height;
    if (!quad.focusChain || fw > quad.focusW || fh > quad.focusH) {  // made (again, larger) at xrEndFrame
        quad.focusWantW = std::max(fw, quad.focusW);
        quad.focusWantH = std::max(fh, quad.focusH);
        return false;
    }
    uint32_t index = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult waited = acquire_wait(quad.focusChain, quad.focusPending, kImageWaitNs, kImageWaitTries, index,
                                         "views4 d3d12: focus layer image wait");
    if (waited != XR_SUCCESS)
        return false;  // (timed out: the image stays acquired, waited on at the next frame; composed this one)
    if (index >= quad.focusImages.size()) {
        next.ReleaseSwapchainImage(quad.focusChain, &release);
        return false;
    }
    const int alphaMode = experiment.focusLayerAlpha.load(std::memory_order_relaxed);
    EyeComposition drawn[2] = {eyes[0], eyes[1]};
    for (int e = 0; e < 2; ++e) {
        EyeComposition& d = drawn[e];
        quad.layerFocusRect[e][0] = e * static_cast<int>(quad.focusW);
        quad.layerFocusRect[e][1] = 0;
        quad.layerFocusRect[e][2] = static_cast<int>(fw);
        quad.layerFocusRect[e][3] = static_cast<int>(fh);
        // FocusLayerPS (as views4_d3d11's v4d3d11_layered): viewTan.x 1, the edge fade, the focus view's texels per
        // display pixel (sharpened above 1.25), the alpha mode in its tens. The periphery is ACE's own: never graded,
        // so neither is the focus.
        const float edge = experiment.focusLayerEdge;
        const double boxTan = d.focusTan[1] - d.focusTan[0], outerTan = d.outerTan[1] - d.outerTan[0];
        const double displayPx = outerTan > 0 ? static_cast<double>(quad.nativeW) * boxTan / outerTan : 0;
        d.viewTan[0] = 1;
        d.viewTan[1] = edge;
        d.viewTan[2] = displayPx > 0 ? static_cast<float>(fw / displayPx) : 0;
        d.viewTan[3] = edge + 10.0f * static_cast<float>(alphaMode);
        std::memset(d.regionTan, 0, sizeof(d.regionTan));
        std::memset(d.color, 0, sizeof(d.color));
        if (experiment.focusLayerTurned) {
            // As ACC's: the layer's frame turned (yaw, then pitch) to the box's centre, a symmetric FOV around it
            // covering the box's corners; FocusLayerPS's region path takes each texel's direction in that frame into
            // the eye's (rotation) and samples the off-axis focus image there (outside the box: alpha 0).
            const double cx = 0.5 * (d.focusTan[0] + d.focusTan[1]), cy = 0.5 * (d.focusTan[2] + d.focusTan[3]);
            const double yaw = -std::atan(cx), pitch = std::atan(cy / std::sqrt(1 + cx * cx));
            const XrQuaternionf qYaw{0, static_cast<float>(std::sin(yaw / 2)), 0, static_cast<float>(std::cos(yaw / 2))};
            const XrQuaternionf qPitch{static_cast<float>(std::sin(pitch / 2)), 0, 0, static_cast<float>(std::cos(pitch / 2))};
            const XrQuaternionf turn = qmul(qYaw, qPitch);
            float back[9];
            to_matrix(qconj(turn), back);  // eye frame -> the turned frame
            float mx = 0, my = 0;
            for (int c = 0; c < 4; ++c) {
                const float x = d.focusTan[c & 1], y = d.focusTan[2 + (c >> 1)], z = -1;
                const float tx = back[0] * x + back[1] * y + back[2] * z, ty = back[3] * x + back[4] * y + back[5] * z,
                            tz = back[6] * x + back[7] * y + back[8] * z;
                mx = std::max(mx, std::fabs(tx / -tz));
                my = std::max(my, std::fabs(ty / -tz));
            }
            const float region[4] = {-mx, mx, my, -my};
            std::memcpy(d.regionTan, region, sizeof(region));
            to_matrix(turn, d.rotation);  // the turned frame -> the eye's (the focus image's)
            quad.layerTurn[e] = turn;
            std::memcpy(quad.layerTurnTan[e], region, sizeof(region));
        }
        std::memcpy(quad.layerFocusTan[e], d.focusTan, sizeof(d.focusTan));
        std::memcpy(quad.layerOuterTan[e], d.outerTan, sizeof(d.outerTan));
    }
    if (drawn[0].color[0] == 0 && eyes[0].color[0] > 0 && !quad.layerGradeLogged) {
        quad.layerGradeLogged = true;
        log_line("views4 d3d12: focus_layer: colour correction isn't applied (the runtime shows ACE's own periphery)");
    }
    images->gpu_scope(true);
    // Modes 0-6 blend into the focus layer's edge from a copy of the periphery (FocusLayerPS's outerTex: ACE's image,
    // the live region per eye as composing reads it); 7-8 (the runtime's own blend, the default) need none. Ctrl+Alt+A
    // in a development build cycles them live, as for LMU and ACC.
    bool outerOk = true;
    if (alphaMode < 7)
        outerOk = quad.compositor.capture_outer(quad.appImages[quad.appAcquired]);
    static int outerMode = -1;
    if (outerMode != (alphaMode < 7)) {
        outerMode = alphaMode < 7;
        logf("views4 d3d12: focus_layer: alpha mode %d: %s", alphaMode,
             alphaMode < 7 ? (outerOk ? "the periphery copied each frame for the edge's blend" : "the periphery's copy failed")
                           : "the focus alone (no periphery copy)");
    }
    const bool ok = outerOk && quad.compositor.draw_focus_layer(focusImage, focusState, quad.focusImages[index], drawn,
                                                                quad.layerFocusRect);
    images->gpu_scope(false);
    next.ReleaseSwapchainImage(quad.focusChain, &release);
    if (!outerOk)
        return false;  // (this frame only: composed as without focus_layer)
    if (!ok) {
        log_line("views4 d3d12: focus_layer: the focus layer failed; composed as without focus_layer from now on");
        quad.focusFailed = true;
        return false;
    }
    // The periphery: each eye's live region of ACE's image, packed from its left (the live periphery draws eye 1 at
    // its region's width, replay_probe's copies too).
    const D3D12_RESOURCE_DESC ad = quad.appImages[quad.appAcquired]->GetDesc();
    const int halfW = static_cast<int>(ad.Width / 2);
    const int lw = std::clamp(static_cast<int>(std::lround(halfW * eyeX)), 1, halfW);
    const int lh = std::clamp(static_cast<int>(std::lround(ad.Height * eyeY)), 1, static_cast<int>(ad.Height));
    for (int e = 0; e < 2; ++e)
        quad.layerOuterRect[e] = {{e * lw, 0}, {lw, lh}};
    quad.layerPeripheryOwn = false;
    if (experiment.focusLayerUpscale > 0 && !quad.upFailed) {
        // focus_layer_periphery_upscale: the periphery enlarged by our pass into its own chain (made at xrEndFrame)
        const double k = experiment.focusLayerUpscale / 100.0;
        const uint32_t uw = static_cast<uint32_t>(std::lround(lw * k)), uh = static_cast<uint32_t>(std::lround(lh * k));
        if (!quad.upChain || uw > quad.upW || uh > quad.upH) {
            quad.upWantW = std::max(uw, quad.upW);
            quad.upWantH = std::max(uh, quad.upH);
        } else {
            uint32_t upIndex = 0;
            XrSwapchainImageReleaseInfo upRelease{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            const XrResult got = acquire_wait(quad.upChain, quad.upPending, kImageWaitNs, kImageWaitTries, upIndex,
                                              "views4 d3d12: periphery upscale image wait");
            if (got == XR_SUCCESS && upIndex < quad.upImages.size()) {
                const float texW = static_cast<float>(ad.Width), texH = static_cast<float>(ad.Height);
                float src[2][4];
                int dst[2][4];
                for (int e = 0; e < 2; ++e) {
                    src[e][0] = e * lw / texW;
                    src[e][1] = 0;
                    src[e][2] = lw / texW;
                    src[e][3] = lh / texH;
                    dst[e][0] = e * static_cast<int>(quad.upW);
                    dst[e][1] = 0;
                    dst[e][2] = static_cast<int>(uw);
                    dst[e][3] = static_cast<int>(uh);
                }
                images->gpu_scope(true);
                const bool up = (alphaMode < 7 || quad.compositor.capture_outer(quad.appImages[quad.appAcquired])) &&
                                quad.compositor.draw_periphery_upscale(quad.upImages[upIndex], src, dst);
                images->gpu_scope(false);
                next.ReleaseSwapchainImage(quad.upChain, &upRelease);
                if (up) {
                    for (int e = 0; e < 2; ++e)
                        quad.layerOuterRect[e] = {{dst[e][0], 0}, {dst[e][2], dst[e][3]}};
                    quad.layerPeripheryOwn = true;
                    static bool said = false;
                    if (!said) {
                        said = true;
                        logf("views4 d3d12: focus_layer: the periphery enlarged %.2fx by our pass: %dx%d of ACE's image -> "
                             "%ux%u per eye (Catmull-Rom), submitted from our own chain",
                             k, lw, lh, uw, uh);
                    }
                }
            } else if (got == XR_SUCCESS) {
                next.ReleaseSwapchainImage(quad.upChain, &upRelease);
            }
        }
    }
    // focus_layer_even_rows: an even periphery rect, the down tangent moved up by the row left off (its FOV then still
    // spans the rect's texels exactly)
    // (both the periphery's and the focus layer's views, any size, live resizes included; quad/even_rect.h)
    if (experiment.focusLayerEvenRows) {
        int changed[2] = {};
        for (int e = 0; e < 2; ++e) {
            changed[0] |= even_rect(quad.layerOuterRect[e].extent.width, quad.layerOuterRect[e].extent.height,
                                    quad.layerOuterTan[e]) ? 1 : 0;
            int32_t fwe = quad.layerFocusRect[e][2], fhe = quad.layerFocusRect[e][3];
            if (!experiment.focusLayerTurned && even_rect(fwe, fhe, quad.layerFocusTan[e])) {
                quad.layerFocusRect[e][2] = fwe;
                quad.layerFocusRect[e][3] = fhe;
                changed[1] = 1;
            }
        }
        static int32_t saidW = 0, saidH = 0, saidFw = 0, saidFh = 0;  // once per size
        if ((changed[0] || changed[1]) && (saidW != lw || saidH != lh || saidFw != static_cast<int32_t>(fw) ||
                                           saidFh != static_cast<int32_t>(fh))) {
            saidW = lw, saidH = lh, saidFw = static_cast<int32_t>(fw), saidFh = static_cast<int32_t>(fh);
            logf("views4 d3d12: focus_layer_even_rows: periphery %dx%d -> %dx%d, focus %ux%u -> %dx%d (the FOV cut by the "
                 "texel left off)", lw, lh, quad.layerOuterRect[0].extent.width, quad.layerOuterRect[0].extent.height, fw,
                 fh, quad.layerFocusRect[0][2], quad.layerFocusRect[0][3]);
        }
    }
    quad.layerTurned = experiment.focusLayerTurned;
    if (quad.layerTurned) {
        static bool turnSaid = false;
        if (!turnSaid) {
            turnSaid = true;
            logf("views4 d3d12: focus_layer_turned: eye 0's focus layer turned to the box's centre (q %.4f %.4f %.4f %.4f), "
                 "symmetric FOV tangents %.4f %.4f %.4f %.4f (the box %.4f %.4f %.4f %.4f in the eye's frame), resampled",
                 quad.layerTurn[0].x, quad.layerTurn[0].y, quad.layerTurn[0].z, quad.layerTurn[0].w, quad.layerTurnTan[0][0],
                 quad.layerTurnTan[0][1], quad.layerTurnTan[0][2], quad.layerTurnTan[0][3], quad.layerFocusTan[0][0],
                 quad.layerFocusTan[0][1], quad.layerFocusTan[0][2], quad.layerFocusTan[0][3]);
        }
    }
    quad.v4Layered = true;
    if (quad.layerCaptures > 0 && quad.composeFrames % 8 == 0) {  // the measuring capture (stalls the GPU: a test)
        --quad.layerCaptures;
        focus_layer_capture(quad.layerPeripheryOwn ? quad.upImages[0] : quad.appImages[quad.appAcquired], focusImage,
                            focusState, static_cast<unsigned long long>(quad.composeFrames));
    }
    images->eye_allow(true);
    if (quad.layered++ == 0)
        logf("views4 d3d12: focus_layer: two layers (eye 0: periphery %dx%d of ACE's image at %d,%d, FOV tangents %.3f %.3f "
             "%.3f %.3f; focus %dx%d over tangents %.3f %.3f %.3f %.3f, feather %.0f%%, edge fade %.0f%%, alpha mode %d, "
             "%.2f focus texels per display pixel); nothing composed at native size",
             lw, lh, quad.layerOuterRect[0].offset.x, quad.layerOuterRect[0].offset.y, drawn[0].outerTan[0],
             drawn[0].outerTan[1], drawn[0].outerTan[2], drawn[0].outerTan[3], fw, fh, drawn[0].focusTan[0],
             drawn[0].focusTan[1], drawn[0].focusTan[2], drawn[0].focusTan[3], experiment.feather * 100,
             experiment.focusLayerEdge * 100, alphaMode, drawn[0].viewTan[2]);
    return true;
}

bool tagForTests = false;
LiveTag tagTest;

// The released eye image's live tag (the core's image_live_tag), kept for views4_submit until the next release.
void replay_tag_read() {
    quad.v4Tag = {};
    quad.v4Why = nullptr;
    quad.v4EyesAlone = false;
    quad.v4ReleaseEnd = endFrames + 1;  // (this frame's xrEndFrame: endFrames counts it before views4_submit)
    if (tagForTests) {
        quad.v4Tag = tagTest;
        return;
    }
    if (quad.appAcquired >= quad.appImages.size()) return;
    LiveTag& t = quad.v4Tag;
    ID3D12Resource* image = quad.appImages[quad.appAcquired];
    t.known = mv12::image_live_tag(image, t.w, t.h, t.launchW, t.launchH);
    // Whether the fix is at work: the first trusted live tag said; while the eyes are live, the releases without one
    // counted by why (ACE's order of acquire and recording isn't known) and said at 1, 10, 100, then every 600th.
    static uint64_t used = 0, missing = 0, by[mv12::kTagStates] = {};
    if (t.below()) {
        if (used++ == 0)
            logf("replay compose: live tag: a trusted tag used (%ux%u of %ux%u): the fix is at work", t.w, t.h,
                 t.launchW, t.launchH);
        return;
    }
    FocusImages* images = focus_images();
    float fx = 1, fy = 1;
    if (!images || !images->eye_region(fx, fy)) return;  // (the eyes at their launch size: nothing to tag)
    const int st = t.known ? mv12::kTagTrusted : mv12::image_live_tag_state(image);
    ++by[st >= 0 && st < mv12::kTagStates ? st : mv12::kTagNone];
    if (++missing == 1 || missing == 10 || missing == 100 || missing % 600 == 0) {
        const auto n = [&](int k) { return static_cast<unsigned long long>(by[k]); };
        logf(
            "replay compose: live eyes (%.0f%% x %.0f%%) without a trusted live tag at release (%llu in all): none "
            "%llu, set before this acquire %llu, stale %llu, written over: clear %llu, whole copy %llu, resolve %llu, "
            "copy %llu, launch-size draw %llu, launch-size pass %llu; tagged at the launch size %llu; trusted live "
            "tags used %llu: the fix is %s",
            fx * 100, fy * 100, static_cast<unsigned long long>(missing), n(mv12::kTagNone), n(mv12::kTagAcquired),
            n(mv12::kTagStale), n(mv12::kTagClear), n(mv12::kTagWholeCopy), n(mv12::kTagResolve),
            n(mv12::kTagCopyRegion), n(mv12::kTagLaunchDraw), n(mv12::kTagLaunchFinal), n(mv12::kTagTrusted),
            static_cast<unsigned long long>(used), used ? "at work" : "inert so far");
    }
}

// Not composed this release: the reason for views4_submit's line; wmr fixed output's own fallback.
void replay_uncomposed(const char* why) {
    quad.v4Why = why;
    fixed_output_upscale_eyes(why);
}

// No focus image to compose (none this frame, or faded out) while ACE's eyes are drawn below their launch size: the
// eyes composed alone (no focus views: opacity 0, no outline, the box outside the view), read by the image's tag, so
// colour correction, the helmet and the FOV crop's padding stay as on composed frames. Not with the focus layer
// working (its periphery goes out of ACE's image: views4_submit sends the tag's rects). False: not done (`why` kept
// for the uncomposed line).
bool replay_eyes_alone(FocusImages* images, const char* why) {
    if (!quad.v4Tag.below() || (experiment.focusLayer && !quad.focusFailed) || !quad.outChain) return false;
    quad.v4Why = why;
    ID3D12Resource* app = quad.appImages[quad.appAcquired];
    EyeComposition eyes[2] = {};
    const HelmetSettings& helmet = helmetSettings;
    V4Helmet helmetFrame = views4_helmet_start(helmet);
    const XrExtent2Di extent = views4_output_extent(quad.outDensity);
    const float fx = quad.v4Tag.fx(), fy = quad.v4Tag.fy();
    for (int e = 0; e < 2; ++e) {
        EyeComposition& c = eyes[e];
        fov_tangents(quad.v4Fov[e], c.outerTan);
        const float outside[4] = {100, 101, 101, 100};  // (left, right, up, down: far outside any eye's view)
        std::memcpy(c.focusTan, outside, sizeof(outside));
        const XrQuaternionf none{0, 0, 0, 1};
        to_matrix(none, c.rotation);
        live_tag_outer(e, fx, fy, c.outerSource);
        c.feather = static_cast<float>(experiment.feather);
        c.border = 0;
        c.cornerRadius = static_cast<float>(experiment.cornerRadius);
        c.shape = experiment.focusShape.load();
        c.sharpness = static_cast<float>(experiment.sharpen.load(std::memory_order_relaxed)) / 100.0f;
        color_grade_constants(color_grade_from_bits(experiment.colorGrade.load(std::memory_order_relaxed)), c.color);
        c.focusOpacity = 0;
        quad.v4Extent[e] = extent;
        views4_helmet_eye(helmet, helmetFrame, e, c, quad.v4SubmitFov[e], quad.v4Extent[e], quad.outDensity, 0);
    }
    views4_output_density(quad.outDensity, "replay compose");
    uint32_t outIndex = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult waited = acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex,
                                         "replay compose: output image wait (eyes alone)");
    if (waited != XR_SUCCESS || outIndex >= quad.outImages.size()) {
        if (waited == XR_SUCCESS) next.ReleaseSwapchainImage(quad.outChain, &release);
        quad.v4Why = waited == XR_TIMEOUT_EXPIRED ? "output wait timed out (eyes alone)" : "output acquire failed";
        quad_fail(waited == XR_TIMEOUT_EXPIRED ? "replay compose: output wait timed out"
                                               : "replay compose: output acquire failed");
        return true;  // (the uncomposed frame at the tag's rects)
    }
    images->gpu_scope(true);
    const bool ok =
        quad.compositor.capture_outer(app) && quad.compositor.compose(nullptr, quad.outImages[outIndex], eyes);
    images->gpu_scope(false);
    next.ReleaseSwapchainImage(quad.outChain, &release);
    if (!ok) {
        quad.v4Why = "the eyes alone composition failed";
        quad_fail("replay compose: the eyes alone failed");
        return true;
    }
    quad.v4Composed = quad.v4EyesAlone = true;
    quad.v4AloneIndex = outIndex;
    views4_helmet_layer(helmet, helmetFrame, eyes, nullptr);
    static std::atomic<uint64_t> aloneFrames{0};
    const uint64_t n = ++aloneFrames;
    if (n == 1 || n % 600 == 0)
        logf(
            "replay compose: eyes alone (%s): ACE's eyes at %ux%u of %ux%u composed without focus views (opacity 0), "
            "read by the image's tag; frame generation not given this frame (%llu such frames)",
            why, quad.v4Tag.w, quad.v4Tag.h, quad.v4Tag.launchW, quad.v4Tag.launchH,
            static_cast<unsigned long long>(n));
    return true;
}

// P3, the API-level path (replay_compose): ACE renders only its two eyes (single-pass stereo); the replay probe has
// drawn both focus views into its own image. Each eye: the outer view is ACE's eye (its half of the image, over the
// FOV it was located with), the focus view the probe's image (its half), over the box centred on the eye's forward
// axis, unturned (the probe's replay renders it there). Composed into the output chain at native size, on ACE's queue.
void replay_compose() {
    quad.v4Composed = quad.v4Layered = quad.v4Upscaled = false;
    quad.fixedWhy = nullptr;
    replay_tag_read();
    if ((!quad.outChain && !quad.outDeferred) || quad.appAcquired >= quad.appImages.size()) {
        quad.v4Why = "no output chain";
        return;
    }
    // Nothing composed this frame: ACE's eyes go to the headset as they are, or with wmr fixed output enlarged into our
    // chain (fixed_output_upscale_eyes; menus, loading, the frames before the first focus image).
    if (!quad.v4FovValid) {
        replay_uncomposed("no located views yet");
        return;
    }
    FocusImages* images = focus_images();
    if (!images) {
        replay_uncomposed("no focus images");
        return;
    }
    images->eye_allow(false);  // until this frame is composed: the uncomposed fallback shows ACE's whole image
    FocusImage focus;
    if (!images->focus_image(focus)) {
        if (!replay_eyes_alone(images, "no focus image this frame")) replay_uncomposed("no focus image this frame");
        return;
    }
    // A stale focus image: the last one held a few frames, then faded out over the eyes, faded in again when a new one
    // comes (quad/focus_images.h FocusHold; [experiment] focus_stale_hold=0 and focus_stale_fade=0: the eyes alone at
    // once, as before).
    static FocusHold hold = [] {
        FocusHold h;
        h.hold = std::clamp(
            static_cast<int>(GetPrivateProfileIntW(L"experiment", L"focus_stale_hold", 2, live.ini.c_str())), 0, 30);
        h.fade = std::clamp(
            static_cast<int>(GetPrivateProfileIntW(L"experiment", L"focus_stale_fade", 4, live.ini.c_str())), 0, 30);
        logf(
            "replay compose: a stale focus image is held %d frame(s), then faded out over %d; a new one fades in over "
            "%d ([experiment] focus_stale_hold / focus_stale_fade; 0/0 the eyes alone at once)",
            h.hold, h.fade, h.fade);
        return h;
    }();
    const FocusHold::Out held = hold.step(focus.serial);
    // Rate-limited: every line of the first 20 stale runs, then of every 50th.
    if (held.event != FocusHold::Event::kNone && (hold.runs <= 20 || hold.runs % 50 == 0)) {
        const unsigned long long serial = focus.serial, run = hold.run, runs = hold.runs;
        switch (held.event) {
            case FocusHold::Event::kWentStale:
                logf(
                    "replay compose: the focus image is unchanged since the last frame (serial %llu, stale run %llu): "
                    "%s",
                    serial, runs,
                    held.step == FocusHold::Step::kHold ? "the last one held"
                                                        : "the eyes go out without focus views until a new one comes");
                break;
            case FocusHold::Event::kFadeStarted:
                logf(
                    "replay compose: still no new focus image after %llu frame(s) (serial %llu): the focus fades out "
                    "over the eyes (opacity %.2f)",
                    run, serial, held.opacity);
                break;
            case FocusHold::Event::kGone:
                logf(
                    "replay compose: the focus faded out after %llu stale frame(s) (serial %llu): the eyes alone until "
                    "a new image comes",
                    run, serial);
                break;
            case FocusHold::Event::kFreshAgain:
                logf(
                    "replay compose: a new focus image again (serial %llu) after %llu stale frame(s) (%llu in all): %s "
                    "(opacity %.2f)",
                    serial, static_cast<unsigned long long>(hold.lastRun),
                    static_cast<unsigned long long>(hold.staleFrames),
                    held.step == FocusHold::Step::kFadeIn ? "fading in" : "composed", held.opacity);
                break;
            case FocusHold::Event::kFadedIn:
                logf("replay compose: the focus faded in again (serial %llu)", serial);
                break;
            default:
                break;
        }
    }
    if (held.step == FocusHold::Step::kGone) {
        if (!replay_eyes_alone(images, "the focus faded out")) replay_uncomposed("the focus faded out");
        return;
    }
    ID3D12Resource* focusImage = focus.image;
    const D3D12_RESOURCE_STATES focusState = static_cast<D3D12_RESOURCE_STATES>(focus.state);
    // A smaller focus size waiting for its features: only the asked box's part of the image drawn at the size before
    // (FocusImage::drawnBox), around the same centre, so the box shows at the size asked at once (focus_crop).
    FocusCrop crop;
    const bool cropped = focus_crop(focus, crop);
    static bool cropSaid = false;
    static double saidBox[4] = {};
    const double drawnX = focus.drawnBox > 0 ? focus.drawnBox : focus.box,
                 drawnY = focus.drawnBoxY > 0 ? focus.drawnBoxY : drawnX;
    if (cropped && (!cropSaid || saidBox[0] != crop.box || saidBox[1] != crop.boxY || saidBox[2] != drawnX ||
                    saidBox[3] != drawnY)) {
        logf(
            "replay compose: crop: the focus image drawn for a box of %.3f x %.3f shown at the %.3f x %.3f asked (its "
            "middle %.0f%% x %.0f%%), until the size asked is drawn",
            drawnX, drawnY, crop.box, crop.boxY, crop.fx * 100, crop.fy * 100);
        cropSaid = true, saidBox[0] = crop.box, saidBox[1] = crop.boxY, saidBox[2] = drawnX, saidBox[3] = drawnY;
    } else if (!cropped && cropSaid) {
        logf("replay compose: crop ended: the focus image drawn at the box shown (%.3f x %.3f)", crop.box, crop.boxY);
        cropSaid = false;
    }
    const double drawnBoxX = drawnX, drawnBoxY = focus.drawnBox > 0 ? drawnY : focus.boxY > 0 ? focus.boxY : focus.box;
    const double box = cropped ? crop.box : focus.box, boxY = cropped ? crop.boxY : focus.boxY;
    const float (&gazeNdc)[2][2] = focus.offset;  // each eye's box centre off its forward axis, as this frame was drawn
    // The live periphery: the share of ACE's eye image this frame was drawn into (its top left): the released image's
    // own tag where it has one (a held focus image's shares can be another frame's), else the frame's.
    float regionX = 1, regionY = 1, eyeX = 1, eyeY = 1;
    images->eye_region(regionX, regionY);
    live_tag_shares(quad.v4Tag, regionX, regionY, eyeX, eyeY);
    if (eyeX != regionX || eyeY != regionY) {  // (the tag and the frame's shares apart: a held image, a resize)
        static uint64_t apart = 0;
        if (++apart <= 5 || apart % 600 == 0)
            logf(
                "replay compose: the image's live tag %ux%u (%.3f x %.3f of %ux%u) and the frame's shares %.3f x %.3f "
                "disagree (%llu composed frame(s) so far): the eyes read by the tag",
                quad.v4Tag.w, quad.v4Tag.h, eyeX, eyeY, quad.v4Tag.launchW, quad.v4Tag.launchH, regionX, regionY,
                static_cast<unsigned long long>(apart));
    }
    ID3D12Resource* app = quad.appImages[quad.appAcquired];
    EyeComposition eyes[2] = {};
    const HelmetSettings& helmet = helmetSettings;
    V4Helmet helmetFrame = views4_helmet_start(helmet);
    const XrExtent2Di extent = views4_output_extent(quad.outDensity);
    const double focusTexels = 0.5 * static_cast<double>(focusImage->GetDesc().Width);  // each eye's half
    for (int e = 0; e < 2; ++e) {
        EyeComposition& c = eyes[e];
        fov_tangents(quad.v4Fov[e], c.outerTan);
        // The box's centre: the gaze offset (half spans off the eye's forward axis) in tangents of the FOV ACE rendered.
        offset_focus_tangents(c.outerTan, box, boxY > 0 ? boxY : box, gazeNdc[e], c.focusTan);
        const XrQuaternionf none{0, 0, 0, 1};
        to_matrix(none, c.rotation);
        float half[4] = {0.5f * static_cast<float>(e), 0, 0.5f, 1};
        if (cropped) focus_crop_source(e, crop.fx, crop.fy, half);
        live_tag_outer(e, eyeX, eyeY, c.outerSource);
        std::memcpy(c.focusSource, half, sizeof(half));
        c.feather = static_cast<float>(experiment.feather);
        c.border = experiment.border ? 0.008f : 0.0f;
        std::memcpy(c.borderColor, experiment.borderColor, sizeof(c.borderColor));
        c.cornerRadius = static_cast<float>(experiment.cornerRadius);
        c.shape = experiment.focusShape.load();
        c.sharpness = static_cast<float>(experiment.sharpen.load(std::memory_order_relaxed)) / 100.0f;
        color_grade_constants(color_grade_from_bits(experiment.colorGrade.load(std::memory_order_relaxed)), c.color);
        c.focusOpacity = held.opacity;
        quad.v4Extent[e] = extent;
        views4_helmet_eye(helmet, helmetFrame, e, c, quad.v4SubmitFov[e], quad.v4Extent[e], quad.outDensity,
                          cropped ? focusTexels * crop.fx : focusTexels);
    }
    // (the trace's record of this frame, both paths: views4_submit's 'layer trace' lines)
    for (int e = 0; e < 2; ++e) {
        std::memcpy(quad.layerFocusTan[e], eyes[e].focusTan, sizeof(eyes[e].focusTan));
        std::memcpy(quad.layerOuterTan[e], eyes[e].outerTan, sizeof(eyes[e].outerTan));
    }
    std::memcpy(quad.layerGaze, focus.offset, sizeof(quad.layerGaze));
    quad.layerBox[0] = box;
    quad.layerBox[1] = boxY;
    ++quad.composeFrames;
    // The focus layer copies the whole image and places it by the drawn box: no crop there (the box at the size before
    // until the size asked is drawn).
    EyeComposition layerEyes[2] = {eyes[0], eyes[1]};
    if (cropped)
        for (int e = 0; e < 2; ++e) {
            offset_focus_tangents(layerEyes[e].outerTan, drawnBoxX, drawnBoxY, gazeNdc[e], layerEyes[e].focusTan);
            const float whole[4] = {0.5f * static_cast<float>(e), 0, 0.5f, 1};
            std::memcpy(layerEyes[e].focusSource, whole, sizeof(whole));
        }
    if (replay_focus_layer(images, focusImage, focusState, cropped ? layerEyes : eyes, eyeX, eyeY)) {
        static bool layerSaid = false;
        if (cropped && !std::exchange(layerSaid, true))
            log_line(
                "views4 d3d12: focus_layer: no crop on the focus layer (it places the whole image): a smaller focus "
                "size shows once it is drawn");
        return;  // two layers this frame: nothing composed at native size
    }
    if (!quad.outChain) {
        // focus_layer without its output chain: made now only for a frame that must be composed (the helmet on, the
        // focus layer failed or off); until its own swapchain is made (a frame or two), ACE's eyes go out as drawn.
        const bool compose = quad.focusFailed || !experiment.focusLayer || eyes[0].helmet > 0 || eyes[1].helmet > 0;
        if (!compose || !quad_output_chain()) {
            quad.v4Why = compose ? "the output chain not made" : "the focus layer's chain not made yet";
            return;
        }
    }
    views4_output_density(quad.outDensity, "replay compose");
    uint32_t outIndex = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded (inside ACE's xrReleaseSwapchainImage, under quad.mutex): timed out, ACE's eyes go out uncomposed this
    // frame and the image, still acquired, is waited on again at the next.
    const XrResult waited =
        acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex, "replay compose: output image wait");
    if (waited != XR_SUCCESS) {
        quad.v4Why = waited == XR_TIMEOUT_EXPIRED ? "output wait timed out" : "output acquire failed";
        quad_fail(waited == XR_TIMEOUT_EXPIRED ? "replay compose: output wait timed out"
                                               : "replay compose: output acquire failed");
        return;
    }
    if (outIndex >= quad.outImages.size()) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        quad.v4Why = "output acquire failed";
        quad_fail("replay compose: output acquire failed");
        return;
    }
    ID3D12Resource* out = quad.outImages[outIndex];
    images->gpu_scope(true);
    const bool outerOk = quad.compositor.capture_outer(app);
    const bool ok = outerOk && quad.compositor.compose(focusImage, out, eyes, focusState);
    if (!ok)
        logf("replay compose: %s failed (the focus image %p in state 0x%x)",
             outerOk ? "the composition" : "the eyes' copy", static_cast<void*>(focusImage),
             static_cast<unsigned>(focusState));
    images->gpu_scope(false);
    int burstIndex = 0;
    if (frame_census_take_capture(burstIndex) && ok)  // the draw census hotkey: ACE's eyes, the focus views, the output
        views4_census_capture(app, focusImage, focusState, out, burstIndex);
    if (experiment.replayEyeCapture) {  // diagnostic: ACE's whole eye image and the composed left eye, about two seconds
                                        // after each change of the live periphery (up to 12 a session)
        static float lastX = -1;
        static int due = 0, taken = 0;
        if (eyeX != lastX) {
            lastX = eyeX;
            due = 150;
        }
        if (due > 0 && --due == 0 && taken < 12 && ok) {
            ++taken;
            logf("replay eye: capture with the periphery at %.0f%% x %.0f%% of its launch size", eyeX * 100, eyeY * 100);
            views4_capture(app, out);
        }
    }
    if (experiment.reportImages && ok && report_images::due(quad.composed + 1)) {
        // Small pictures for the report zip: the composed left eye and the left focus view, saved by a thread of ours.
        static const auto used = std::make_shared<std::atomic<uint64_t>>(0);
        const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures" / L"report";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::wstring stem = (dir / (L"report-f" + std::to_wstring(quad.composed + 1))).wstring();
        const bool output = quad.compositor.save_report_image(out, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                              stem + L"-output-left.png", 2, used);
        const bool focusQueued =
            quad.compositor.save_report_image(focusImage, focusState, stem + L"-focus-left.png", 2, used);
        logf(
            "report images: composed frame %llu: the left eye's output %s, the left focus view %s (saved by a thread "
            "of ours once the GPU is past the copy; \"report images:\" lines name the files)",
            static_cast<unsigned long long>(quad.composed + 1), output ? "queued" : "NOT queued",
            focusQueued ? "queued" : "NOT queued");
    }
    next.ReleaseSwapchainImage(quad.outChain, &release);
    if (!ok) {
        quad.v4Why = "the composition failed";
        quad_fail("replay compose failed");
        return;
    }
    quad.v4Composed = true;
    framegen_record(outIndex, eyes);
    images->eye_allow(true);
    views4_helmet_layer(helmet, helmetFrame, eyes, nullptr);
    if (quad.composed++ == 0)
        logf("replay compose: first composed frame: eye 0 outer tangents %.3f/%.3f/%.3f/%.3f, focus +-%.3f x +-%.3f "
             "(box %.0f%%), output %dx%d per eye",
             eyes[0].outerTan[0], eyes[0].outerTan[1], eyes[0].outerTan[2], eyes[0].outerTan[3], eyes[0].focusTan[1],
             eyes[0].focusTan[2], box * 100, extent.width, extent.height);
}

}  // namespace

// focus_layer on ACE's API path (under quad.mutex, at xrEndFrame: the session is known here): the focus views'
// swapchain made at the size replay_compose asked for (both eyes side by side), made again larger when the focus image
// grows (a live resize). Fails once: composed as without focus_layer for the session.
// focus_layer_periphery_upscale's chain (under quad.mutex, at xrEndFrame): made at the size replay_focus_layer asked
// for, again larger when that grows. Fails once: the periphery as ACE drew it.
static void replay_upscale_chain(XrSession session) {
    if (!experiment.focusLayerUpscale || quad.upFailed || !quad.upWantW || !quad.upWantH)
        return;
    if (quad.upChain && quad.upWantW <= quad.upW && quad.upWantH <= quad.upH)
        return;
    if (quad.upChain) {
        next.DestroySwapchain(quad.upChain);
        quad.upChain = XR_NULL_HANDLE;
        quad.upImages.clear();
        quad.upPending = {};
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = kHelmetLayerFormat;  // RGBA8 sRGB, as ACE's own eye chain
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = 2 * quad.upWantW;
    info.height = quad.upWantH;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("views4 d3d12: focus_layer: the periphery upscale's swapchain %ux%u failed (%d); the periphery as ACE drew it",
             info.width, info.height, r);
        if (chain)
            next.DestroySwapchain(chain);
        quad.upFailed = true;
        return;
    }
    quad.upChain = chain;
    quad.upImages.clear();
    for (const auto& image : images)
        quad.upImages.push_back(image.texture);
    quad.upPending = {};
    quad.upW = quad.upWantW;
    quad.upH = quad.upWantH;
    logf("views4 d3d12: focus_layer: the periphery upscale's swapchain %p %ux%u (%u images)", static_cast<void*>(chain),
         info.width, info.height, count);
}

// The clean mirror's D3D12 copies on the game's queue (layer/mirror/) as the layer's own GPU work, as the compositor's
// (FocusImages::gpu_scope: ACE's replay hooks skip it); nothing for a game without focus images.
void layer_gpu_scope(bool ours) {
    if (FocusImages* images = focus_images())
        images->gpu_scope(ours);
}

static void replay_focus_chain(XrSession session) {
    if (!experiment.focusLayer || !experiment.replayCompose || quad.focusFailed || !quad.focusWantW || !quad.focusWantH)
        return;
    if (quad.focusChain && quad.focusWantW <= quad.focusW && quad.focusWantH <= quad.focusH)
        return;
    if (quad.focusChain) {  // too small for the focus image now
        next.DestroySwapchain(quad.focusChain);
        quad.focusChain = XR_NULL_HANDLE;
        quad.focusImages.clear();
        quad.focusPending = {};
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = kHelmetLayerFormat;  // RGBA8 sRGB: alpha for the feather, whatever ACE's format
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = 2 * quad.focusWantW;
    info.height = quad.focusWantH;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("views4 d3d12: focus_layer: its swapchain %ux%u failed (%d); composed as without it", info.width, info.height, r);
        if (chain)
            next.DestroySwapchain(chain);
        quad.focusFailed = true;
        return;
    }
    quad.focusChain = chain;
    mirror_focus_chain(chain);  // its layers are the focus the clean mirror stacks (layer/mirror.h)
    quad.focusImages.clear();
    for (const auto& image : images)
        quad.focusImages.push_back(image.texture);
    quad.focusPending = {};
    quad.focusW = quad.focusWantW;
    quad.focusH = quad.focusWantH;
    logf("views4 d3d12: focus_layer: focus views' swapchain %p %ux%u (%u images, RGBA8 sRGB, alpha per focus_layer_alpha); "
         "the %ux%u output chain %s",
         static_cast<void*>(chain), info.width, info.height, count, quad.outInfo.width, quad.outInfo.height,
         quad.outChain ? "made, unused while it runs" : "not made (only if a frame must be composed)");
}

// The game's eye image is composed (views4_compose, replay_compose) before the runtime gets it back.
XrResult XRAPI_CALL layerReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* info) {
    frame_threads_note(FrameCall::kRelease, swapchain);  // ([experiment] frame_threads_log)
    game->swapchain_releasing(swapchain);  // the game's last change before the runtime reads the image (ATS's corner)
    if (experiment.d3d11CaptureFrame)
        d3d11_capture_release(swapchain, endFrames);
    if (views4_outline_on())
        views4_outline_draw(swapchain);  // on ACE's queue, after its frame, before the runtime reads it
    v4d3d11_hold_released(swapchain);  // copy_at_release: the game's image copied before the runtime gets it back
    if (!experiment.views4 && swapchain == measuredEyeChain.load(std::memory_order_relaxed))
        gpu_frame_timer_mark(GpuMark::kRendered);  // baseline with gpu_frame_timing: the game's own frame
    if (experiment.replayCompose) {
        std::lock_guard guard(quad.mutex);
        if (swapchain == quad.appChain) {
            // (gpu_frame_timing: ACE's frame ends here on the API path, its composition after; neither branch below
            // nor the baseline's chain marks it there)
            gpu_frame_timer_mark(GpuMark::kRendered);
            replay_compose();  // reads ACE's image on its queue before the runtime gets it back
            gpu_frame_timer_mark(GpuMark::kComposed);
        }
    }
    if (experiment.views4Compose) {
        std::lock_guard guard(quad.mutex);
        if (swapchain == quad.appChain) {
            gpu_frame_timer_mark(GpuMark::kRendered);
            const int64_t t0 = qpc_now();
            views4_compose();  // reads the image on ACE's queue before the runtime gets it back
            cpu.compose.add(qpc_now() - t0);
            gpu_frame_timer_mark(GpuMark::kComposed);
        }
    }
    return next.ReleaseSwapchainImage(swapchain, info);
}

namespace {

// focus_layer's wobble trace, one frame (under quad.mutex): what the runtime gets for each eye's periphery and focus,
// against ACE's own view, and what the focus was drawn with. "layered": two layers (focus_layer), else composed.
void layer_trace(const XrCompositionLayerProjection* proj, const XrCompositionLayerProjectionView* periphery,
                 const XrCompositionLayerProjectionView* focus, XrCompositionLayerFlags focusFlags, XrTime displayTime,
                 bool layered) {
    const auto nextTypes = [](const void* chain) {
        std::string s;
        for (auto* b = static_cast<const XrBaseInStructure*>(chain); b && s.size() < 60; b = b->next)
            s += (s.empty() ? "" : ",") + std::to_string(static_cast<int>(b->type));
        return s.empty() ? std::string("none") : s;
    };
    for (uint32_t v = 0; v < 2 && v < proj->viewCount; ++v) {
        const XrCompositionLayerProjectionView& g = proj->views[v];
        const XrFovf& gf = g.fov;
        logf("layer trace %s: frame %llu t %lld eye %u: ACE pose %.4f %.4f %.4f q %.5f %.5f %.5f %.5f fov %.4f %.4f %.4f %.4f "
             "rect %d,%d %dx%d next %s flags 0x%llx space %p | periphery fov %.4f %.4f %.4f %.4f rect %d,%d %dx%d next %s | "
             "focus fov %.4f %.4f %.4f %.4f rect %d,%d %dx%d next %s flags 0x%llx | drawn: gaze %.4f %.4f box %.4f %.4f "
             "focusTan %.4f %.4f %.4f %.4f outerTan %.4f %.4f %.4f %.4f",
             layered ? "layered" : "composed", static_cast<unsigned long long>(quad.composeFrames),
             static_cast<long long>(displayTime), v, g.pose.position.x, g.pose.position.y, g.pose.position.z,
             g.pose.orientation.x, g.pose.orientation.y, g.pose.orientation.z, g.pose.orientation.w, std::tan(gf.angleLeft),
             std::tan(gf.angleRight), std::tan(gf.angleUp), std::tan(gf.angleDown), g.subImage.imageRect.offset.x,
             g.subImage.imageRect.offset.y, g.subImage.imageRect.extent.width, g.subImage.imageRect.extent.height,
             nextTypes(g.next).c_str(), static_cast<unsigned long long>(proj->layerFlags), static_cast<void*>(proj->space),
             std::tan(periphery[v].fov.angleLeft), std::tan(periphery[v].fov.angleRight), std::tan(periphery[v].fov.angleUp),
             std::tan(periphery[v].fov.angleDown), periphery[v].subImage.imageRect.offset.x,
             periphery[v].subImage.imageRect.offset.y, periphery[v].subImage.imageRect.extent.width,
             periphery[v].subImage.imageRect.extent.height, nextTypes(periphery[v].next).c_str(),
             focus ? std::tan(focus[v].fov.angleLeft) : 0.0f, focus ? std::tan(focus[v].fov.angleRight) : 0.0f,
             focus ? std::tan(focus[v].fov.angleUp) : 0.0f, focus ? std::tan(focus[v].fov.angleDown) : 0.0f,
             focus ? focus[v].subImage.imageRect.offset.x : 0, focus ? focus[v].subImage.imageRect.offset.y : 0,
             focus ? focus[v].subImage.imageRect.extent.width : 0, focus ? focus[v].subImage.imageRect.extent.height : 0,
             focus ? nextTypes(focus[v].next).c_str() : "-", static_cast<unsigned long long>(focusFlags),
             quad.layerGaze[v][0], quad.layerGaze[v][1], quad.layerBox[0], quad.layerBox[1], quad.layerFocusTan[v][0],
             quad.layerFocusTan[v][1], quad.layerFocusTan[v][2], quad.layerFocusTan[v][3], quad.layerOuterTan[v][0],
             quad.layerOuterTan[v][1], quad.layerOuterTan[v][2], quad.layerOuterTan[v][3]);
    }
}

// focus_layer=2: each focus view (`views`: its eye's pose, its own FOV and image) as a quad seen by that eye only,
// placed by focus_quad (quad/focus_quad.h).
void views4_focus_quads(const XrCompositionLayerProjectionView (&views)[2], XrCompositionLayerFlags flags, XrSpace space,
                        XrCompositionLayerQuad (&quads)[2]) {
    const float distance = static_cast<float>(experiment.focusQuadDistance.load(std::memory_order_relaxed));
    for (int v = 0; v < 2; ++v) {
        const FocusQuad placed = focus_quad(views[v].pose, views[v].fov, distance);
        XrCompositionLayerQuad& q = quads[v];
        q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        q.layerFlags = flags;
        q.space = space;
        q.eyeVisibility = v == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
        q.subImage = views[v].subImage;
        q.pose = placed.pose;
        q.size = placed.size;
    }
    static float logged = 0;
    if (logged != distance) {
        logged = distance;
        logf("views4 %s: focus_layer=2: eye 0's quad %.2f x %.2f m, %.0f m out (its image %dx%d)",
             experiment.replayCompose ? "d3d12" : "d3d11", quads[0].size.width,
             quads[0].size.height, distance, quads[0].subImage.imageRect.extent.width,
             quads[0].subImage.imageRect.extent.height);
    }
}

// Live periphery: one frame's part in a run of frames without focus views (quad/live_tag.h UncomposedRun); a run's
// line when it ends: the first 20 runs, then every 50th.
void uncomposed_note(const UncomposedRun::Frame& f) {
    UncomposedRun::Ended e;
    if (!quad.v4Uncomposed.step(f, e) || (e.run > 20 && e.run % 50 != 0)) return;
    logf(
        "views4 uncomposed: run %llu: %llu frame(s) without focus views (%s): ACE's eyes at %ux%u, %s; eye 0 sent at "
        "%d,%d %dx%d",
        static_cast<unsigned long long>(e.run), static_cast<unsigned long long>(e.frames), e.at.why, e.at.w, e.at.h,
        e.at.alone ? "composed alone into our output (read by the image's live tag)"
                   : "ACE's layer at the image's live tag (packed at the live width, no depth info)",
        e.at.rect[0], e.at.rect[1], e.at.rect[2], e.at.rect[3]);
}

// ACE's own layer, not composed this frame, while its image was drawn below the launch size (the image's live tag,
// kept since its release): each eye's rect the tag's, eye e at e x the live width; no depth info (it describes ACE's
// whole eye); pose and FOV ACE's. False: not below (ACE's layer as it is, as before).
bool views4_uncomposed_live(std::vector<XrCompositionLayerProjectionView>& views) {
    if (!quad.v4Tag.below() || views.size() != 2) {
        uncomposed_note({});
        return false;
    }
    UncomposedRun::Frame f;
    f.why = quad.v4ReleaseEnd != endFrames ? "an xrEndFrame without a new release"
            : quad.v4Why                   ? quad.v4Why
                                           : "not composed";
    f.w = quad.v4Tag.w, f.h = quad.v4Tag.h;
    for (uint32_t v = 0; v < 2; ++v) {
        int32_t r[4];
        live_tag_rect(quad.v4Tag, v, r);
        views[v].subImage.imageRect = {{r[0], r[1]}, {r[2], r[3]}};
        views[v].next = nullptr;
        if (v == 0) std::memcpy(f.rect, r, sizeof(r));
    }
    uncomposed_note(f);
    return true;
}

}  // namespace

void views4_live_tag_for_tests(bool on, const LiveTag& tag) {
    std::lock_guard guard(quad.mutex);
    tagForTests = on;
    tagTest = tag;
}

XrResult views4_submit(XrSession session, const XrFrameEndInfo* info) {
    std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
    XrCompositionLayerQuad helmetLayers[kHelmetQuadsMax] = {};  // the helmet's own layer (its bands), over the composed scene
    int helmetCount = 0, helmetAfter = -1;
    // focus_layer: the focus views' projection layer, right over the periphery's (`focusAfter`), under the helmet.
    XrCompositionLayerProjection focusLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView focusViews[2] = {};
    XrCompositionLayerQuad focusQuads[2] = {};  // focus_layer=2: the same images as a quad per eye
    int focusAfter = -1;
    // focus_layer's alpha mode, cycled live by Ctrl+Alt+A (on the press): which blend the runtime really does. A
    // diagnostic hotkey: development builds only (dev_build.h).
    if (simqvfr::kDevBuild && experiment.focusLayer) {
        static bool held = false;
        const bool down = key_held(KeyCombo{'A', true, true, false});
        if (down && !held) {
            const int nextMode = (experiment.focusLayerAlpha.load() + 1) % 9;
            experiment.focusLayerAlpha = nextMode;
            static const char* const kModes[9] = {"unpremultiplied (the layer's flag set)", "premultiplied in linear light",
                                                  "premultiplied in sRGB-encoded values",
                                                  "DIAGNOSTIC: the box our copy of the periphery, opaque",
                                                  "DIAGNOSTIC: the focus layer invisible (alpha 0)",
                                                  "DIAGNOSTIC: the box our periphery copy at alpha 0.5, premultiplied linear",
                                                  "DIAGNOSTIC: the box our periphery copy at alpha 0.5, premultiplied sRGB-encoded",
                                                  "the focus alone, feather in alpha, premultiplied sRGB-encoded (no periphery copy)",
                                                  "the focus alone, feather in alpha, premultiplied in linear light (no periphery copy)"};
            logf("live: focus_layer_alpha=%d: alpha %s (Ctrl+Alt+A)", nextMode, kModes[nextMode]);
        }
        held = down;
    }
    const int alphaMode = experiment.focusLayerAlpha.load(std::memory_order_relaxed);
    if (experiment.replayCompose) {  // the wobble trace: Ctrl+Alt+W (development builds), or focus_layer_trace at frame 600
        static bool traceHeld = false;
        const bool down = simqvfr::kDevBuild && key_held(KeyCombo{'W', true, true, false});
        std::lock_guard guard(quad.mutex);
        if (down && !traceHeld) {
            quad.traceFrames = 270;
            quad.layerCaptures = experiment.focusLayer ? 8 : 0;  // and 8 image pairs, every 8th frame (focus_layer)
            log_line("layer trace: 270 frames (Ctrl+Alt+W)");
        }
        traceHeld = down;
        if (!quad.traceAutoDone && experiment.focusLayerTrace && quad.composeFrames >= 600) {
            quad.traceAutoDone = true;
            quad.traceFrames = 270;
            log_line("layer trace: 270 frames ([experiment] focus_layer_trace, at the 600th frame)");
        }
    }
    if (experiment.focusLayer && experiment.replayCompose) {
        std::lock_guard guard(quad.mutex);
        replay_focus_chain(session);  // ACE: the focus views' swapchain, once replay_compose knows their size
        replay_upscale_chain(session);  // and the periphery upscale's (focus_layer_periphery_upscale)
    }
    std::vector<XrCompositionLayerProjection> projections;
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    projections.reserve(info->layerCount);
    views.reserve(info->layerCount);
    const bool measured = cpu.realEndFrame && cpu.msPerTick > 0 && (experiment.views4 || experiment.measure);
    SceneFrame scene;
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layers[i]);
        if (proj->viewCount != 2 && proj->viewCount != 0)
            scene.observe(SceneEvidence::Unknown);
        if (views4_outline_on() && proj->viewCount > 0) {
            std::lock_guard guard(v4outline.mutex);
            if (!v4outline.chain)
                v4outline.chain = proj->views[0].subImage.swapchain;  // ACE's eye chain
        }
        auto& copy = views.emplace_back(proj->views, proj->views + proj->viewCount);
        if (experiment.replayCompose && proj->viewCount == 2 && focusAfter < 0) {
            std::lock_guard guard(quad.mutex);
            if (quad.v4Layered && proj->views[0].subImage.swapchain == quad.appChain) {
                // focus_layer (replay_focus_layer): the periphery out of ACE's own image (its live region, over the FOV it
                // rendered), the focus views a layer of their own over it, each with the eye's pose and the box's FOV.
                quad.v4Layered = false;
                scene.observe(SceneEvidence::Present);
                uncomposed_note({});
                for (uint32_t v = 0; v < 2; ++v) {
                    if (quad.layerPeripheryOwn)  // focus_layer_periphery_upscale: our enlarged copy
                        copy[v].subImage.swapchain = quad.upChain;
                    copy[v].fov = tangents_fov(quad.layerOuterTan[v]);
                    copy[v].next = nullptr;  // depth info would describe ACE's whole eye
                    copy[v].subImage.imageRect = quad.layerOuterRect[v];
                    copy[v].subImage.imageArrayIndex = 0;
                    focusViews[v] = copy[v];
                    focusViews[v].fov = tangents_fov(quad.layerFocusTan[v]);
                    if (quad.layerTurned) {  // focus_layer_turned: the turned frame and its symmetric FOV
                        focusViews[v].pose.orientation = qmul(copy[v].pose.orientation, quad.layerTurn[v]);
                        focusViews[v].fov = tangents_fov(quad.layerTurnTan[v]);
                    }
                    focusViews[v].subImage.swapchain = quad.focusChain;
                    focusViews[v].subImage.imageRect = {{quad.layerFocusRect[v][0], quad.layerFocusRect[v][1]},
                                                        {quad.layerFocusRect[v][2], quad.layerFocusRect[v][3]}};
                }
                projections.push_back(*proj);
                projections.back().views = copy.data();
                layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
                focusLayer.layerFlags = proj->layerFlags | XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                if (alphaMode == 0)
                    focusLayer.layerFlags |= XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                else
                    focusLayer.layerFlags &= ~static_cast<XrCompositionLayerFlags>(XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
                focusLayer.space = proj->space;
                focusLayer.viewCount = 2;
                focusLayer.views = focusViews;
                focusAfter = static_cast<int>(i);
                if (experiment.focusLayer == 2)
                    views4_focus_quads(focusViews, focusLayer.layerFlags, proj->space, focusQuads);
                if (quad.traceFrames > 0) {
                    --quad.traceFrames;
                    layer_trace(proj, copy.data(), focusViews, focusLayer.layerFlags, info->displayTime, true);
                }
                continue;
            }
        }
        if ((experiment.views4Compose || experiment.replayCompose) && proj->viewCount == 2) {
            std::lock_guard guard(quad.mutex);
            if (quad.v4Composed && proj->views[0].subImage.swapchain == quad.appChain) {
                // The composed output (at its density's size), with ACE's own pose and FOV for each eye.
                quad.v4Composed = false;
                if (quad.v4EyesAlone) {  // (no focus image: no record for frame generation; its image still guarded)
                    quad.fgSubmitted = quad.v4AloneIndex;
                    UncomposedRun::Frame f;
                    f.why = quad.v4Why ? quad.v4Why : "eyes alone", f.alone = true;
                    f.w = quad.v4Tag.w, f.h = quad.v4Tag.h;
                    const int32_t r[4] = {0, 0, quad.v4Extent[0].width, quad.v4Extent[0].height};
                    std::memcpy(f.rect, r, sizeof(r));
                    uncomposed_note(f);
                } else {
                    scene.observe(SceneEvidence::Present);
                    quad.fgSubmitted = quad.fgLast;  // frame generation: this frame's image (framegen_d3d12/)
                    quad.fgSubmittedFrame = endFrames;
                    uncomposed_note({});
                }
                for (uint32_t v = 0; v < 2; ++v) {
                    log_submitted_fov(v, copy[v].fov, quad.v4SubmitFov[v]);
                    // The FOV the output was composed over (ACE's rendered projection), which is what
                    // the runtime must display it with, whatever ACE's own projection view says.
                    copy[v].fov = quad.v4SubmitFov[v];
                    copy[v].next = nullptr;  // depth info would describe ACE's quarters, not the output
                    copy[v].subImage.swapchain = quad.outChain;
                    const uint32_t eyeW = quad.outDensity.eyeW ? quad.outDensity.eyeW : quad.nativeW;
                    copy[v].subImage.imageRect = {{static_cast<int32_t>(v * eyeW), 0}, quad.v4Extent[v]};
                    copy[v].subImage.imageArrayIndex = 0;
                }
                if (experiment.fixedOutput && experiment.replayCompose) fixed_output_composed(proj, copy.data());
                projections.push_back(*proj);
                projections.back().views = copy.data();
                layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
                if (experiment.replayCompose && quad.traceFrames > 0) {
                    --quad.traceFrames;
                    layer_trace(proj, copy.data(), nullptr, 0, info->displayTime, false);
                }
                views4_helmet_submit(session, static_cast<int>(i), helmetLayers, helmetCount, helmetAfter);
                continue;
            }
            // wmr fixed output, ACE's API path: a frame not composed still goes out on our chain at the recommended
            // size (ACE's eyes enlarged into it this frame, or its last image again); ACE's chain only before ours
            // ever held an image (logged).
            if (experiment.fixedOutput && experiment.replayCompose && quad.outChain &&
                proj->views[0].subImage.swapchain == quad.appChain && fixed_output_submit(proj, copy)) {
                projections.push_back(*proj);
                projections.back().views = copy.data();
                layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
                if (quad.traceFrames > 0) {
                    --quad.traceFrames;
                    layer_trace(proj, copy.data(), nullptr, 0, info->displayTime, false);
                }
                continue;
            }
        }
        if (experiment.replayCompose && proj->viewCount == 2) {
            std::lock_guard guard(quad.mutex);
            if (proj->views[0].subImage.swapchain == quad.appChain && views4_uncomposed_live(copy)) {
                projections.push_back(*proj);
                projections.back().views = copy.data();
                layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
                if (quad.traceFrames > 0) {
                    --quad.traceFrames;
                    layer_trace(proj, copy.data(), nullptr, 0, info->displayTime, false);
                }
                continue;
            }
        }
        if (experiment.replayCompose)
            continue;  // the API-level path: not composed this frame (no focus image yet): ACE's eyes as they are
        SceneEvidence composedScene = SceneEvidence::Absent;
        // Separate views (qvfr_separate_views, LMU): each eye an image of its own, whole; composed from the adapter's atlas,
        // or (no four views this frame: menus, loading) submitted as it is. None of the shared-target rects below apply.
        if (experiment.views4ComposeD3D11 && proj->viewCount == 2 && game->qvfr_separate_views()) {
            bool layered = false;
            d3d11_compose_timer_begin();  // the overlay's layer GPU time (probe/d3d11_compose_timer.h)
            bool composed;
            {
                // The layer's own draws on the game's context: never seen by a game's context hooks (ACC's API path
                // would take the compositor's passes for its own).
                const context_hooks::Bypass ours;
                composed = v4d3d11_compose(session, proj, copy, focusAfter < 0 ? &focusViews : nullptr, &layered,
                                           info->displayTime, measured ? &composedScene : nullptr);
            }
            d3d11_compose_timer_end();
            if (composed) {
                scene.observe(composedScene);
                // A quad view session (native_quad.cpp): the focus views are this layer's views 2-3, which the runtime
                // composes itself (frames without them get copies of the eyes there, at the layer's bottom edge).
                const bool quadViews = layered && nativeQuad.active;
                if (quadViews)
                    copy.insert(copy.end(), {focusViews[0], focusViews[1]});
                projections.push_back(*proj);
                projections.back().views = copy.data();
                projections.back().viewCount = static_cast<uint32_t>(copy.size());
                layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
                if (layered && !quadViews) {
                    // The same space and flags as the game's layer, blended over it by its (unpremultiplied) alpha.
                    focusLayer.layerFlags = proj->layerFlags | XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    if (alphaMode == 0)  // FocusLayerPS's faded edge, unpremultiplied
                        focusLayer.layerFlags |= XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                    else
                        focusLayer.layerFlags &= ~static_cast<XrCompositionLayerFlags>(XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
                    focusLayer.space = proj->space;
                    focusLayer.viewCount = 2;
                    focusLayer.views = focusViews;
                    focusAfter = static_cast<int>(i);
                    if (experiment.focusLayer == 2)
                        views4_focus_quads(focusViews, focusLayer.layerFlags, proj->space, focusQuads);
                }
                std::lock_guard guard(quad.mutex);
                views4_helmet_submit(session, static_cast<int>(i), helmetLayers, helmetCount, helmetAfter);
            } else {
                // No four views this frame, yet the game rendered its eyes into the top-left of their images (the focus
                // views didn't come): that part of each submitted, over the eye's whole field of view, where the whole
                // image would show the eye small in a corner.
                copy.assign(proj->views, proj->views + proj->viewCount);  // as the game gave them
                bool changed = false;
                unsigned ew[2] = {}, eh[2] = {};
                if (game->qvfr_eye_extent(ew, eh)) {
                    bool cut = true;
                    for (uint32_t v = 0; v < 2 && cut; ++v) {
                        const XrRect2Di& r = proj->views[v].subImage.imageRect;
                        cut = ew[v] > 0 && eh[v] > 0 && static_cast<int32_t>(ew[v]) <= r.extent.width &&
                              static_cast<int32_t>(eh[v]) <= r.extent.height;
                    }
                    if (cut)
                        for (uint32_t v = 0; v < 2; ++v)
                            copy[v].subImage.imageRect.extent = {static_cast<int32_t>(ew[v]), static_cast<int32_t>(eh[v])};
                    changed = cut;
                }
                // Native quad views with the FOV crop: the eyes padded out to the runtime's (issue 29: Pimax stretched
                // the cropped eyes over its whole eye in menus, and in race frames without focus views).
                if (copy.size() == 2 && v4d3d11_pad_eyes(session, copy, info->displayTime))
                    changed = true;
                if (changed) {
                    projections.push_back(*proj);
                    projections.back().views = copy.data();
                    layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
                }
            }
            continue;
        }
        Views4Frame latest{};
        const bool recorded = game->qvfr_latest_frame(latest);  // the rendered sizes (live resolution)
        // The game drew only its eyes this frame, each over its whole half (X-Plane's menu): submitted as it is.
        if (latest.eyesOnly) {
            if (!v4EyesOnlyLogged) {
                logf("views4: the game drew its eyes only (no four views): submitted as it is, uncomposed");
                v4EyesOnlyLogged = true;
            }
            continue;
        }
        v4EyesOnlyLogged = false;
        const Views4Layout layout = views4_with_live(experiment.views4Layout, latest.live, latest.width, latest.height);
        bool gameLayout = true;
        for (uint32_t v = 0; v < proj->viewCount; ++v)
            gameLayout &= copy[v].subImage.imageRect.offset.x == static_cast<int32_t>(v) * copy[v].subImage.imageRect.extent.width;
        if (!gameLayout) {
            scene.observe(SceneEvidence::Unknown);
            continue;
        }
        if (proj->viewCount == 2 && game->qvfr_eye_columns() && game->qvfr_wants_game_image())
            v4d3d11_game_image(proj, layout);
        bool composedColumns = false, layeredColumns = false;
        if (experiment.views4ComposeD3D11 && proj->viewCount == 2 && game->qvfr_eye_columns()) {
            d3d11_compose_timer_begin();
            // focus_layer: the periphery as the game's eye views (their regions of its image), the focus views a layer
            // of their own over them; nothing composed at the output's size (v4d3d11_compose, v4d3d11_layered).
            composedColumns = v4d3d11_compose(session, proj, copy, focusAfter < 0 ? &focusViews : nullptr,
                                              &layeredColumns, info->displayTime, measured ? &composedScene : nullptr);
            d3d11_compose_timer_end();
        }
        if (composedColumns) {
            scene.observe(composedScene);
            projections.push_back(*proj);
            projections.back().views = copy.data();
            layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
            if (layeredColumns) {  // as for separate views above: the game's space and flags, alpha per alphaMode
                focusLayer.layerFlags = proj->layerFlags | XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                if (alphaMode == 0)  // FocusLayerPS's faded edge, unpremultiplied
                    focusLayer.layerFlags |= XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                else
                    focusLayer.layerFlags &= ~static_cast<XrCompositionLayerFlags>(XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
                focusLayer.space = proj->space;
                focusLayer.viewCount = 2;
                focusLayer.views = focusViews;
                focusAfter = static_cast<int>(i);
                if (experiment.focusLayer == 2)
                    views4_focus_quads(focusViews, focusLayer.layerFlags, proj->space, focusQuads);
            }
            std::lock_guard guard(quad.mutex);
            views4_helmet_submit(session, static_cast<int>(i), helmetLayers, helmetCount, helmetAfter);
            continue;
        }
        for (uint32_t v = 0; v < proj->viewCount; ++v) {
            // ACE submits halves of its target (W/2 x H each): point them at view v (or v + 2). A game in eye
            // columns (ACC) submits the whole texture in each eye's image: keep the offset, move and cut to the view.
            XrRect2Di& rect = copy[v].subImage.imageRect;
            const int shown = static_cast<int>(v + (experiment.views4ShowCopies ? 2 : 0));
            const ViewRect view = game->qvfr_eye_columns()
                                      ? views4_rect_eye_columns(layout, shown, 2 * rect.extent.width, rect.extent.height)
                                      : views4_rect(layout, shown, 2 * rect.extent.width, rect.extent.height);
            if (game->qvfr_eye_columns()) {
                rect.offset.x += view.left - static_cast<int>(v) * rect.extent.width;
                rect.offset.y += view.top;
            } else {
                rect.offset.x = view.left;
            }
            rect.extent.width = view.width;
            rect.extent.height = view.height;
            if (!views4RectsLogged)
                logf("views4: projection view %u submitted as rect=%d,%d %dx%d", v, rect.offset.x, rect.offset.y,
                     rect.extent.width, rect.extent.height);
        }
        if (proj->viewCount == 2)
            scene.observe(scene_record(recorded, latest.eyesOnly));
        views4RectsLogged = true;
        projections.push_back(*proj);
        projections.back().views = copy.data();
        layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back());
    }
    for (int b = helmetCount - 1; b >= 0; --b)  // over the scene, under the overlay and the menu
        layers.insert(layers.begin() + helmetAfter + 1, reinterpret_cast<const XrCompositionLayerBaseHeader*>(&helmetLayers[b]));
    // Inserted after the helmet's, so they land directly over the periphery, under them.
    if (focusAfter >= 0 && experiment.focusLayer == 2) {
        layers.insert(layers.begin() + focusAfter + 1, {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&focusQuads[0]),
                                                         reinterpret_cast<const XrCompositionLayerBaseHeader*>(&focusQuads[1])});
    } else if (focusAfter >= 0) {
        layers.insert(layers.begin() + focusAfter + 1, reinterpret_cast<const XrCompositionLayerBaseHeader*>(&focusLayer));
    }
    XrFrameEndInfo submitted = *info;
    submitted.layers = layers.data();
    submitted.layerCount = static_cast<uint32_t>(layers.size());
    // Frame generation (layer/framegen.h): what goes to the runtime kept, to fill the slot after it.
    const bool kept = framegen_keep(&submitted);
    const XrResult r = next.EndFrame(session, &submitted);
    pacing.scenes.submit(measured, XR_SUCCEEDED(r) ? scene.evidence : SceneEvidence::Absent);
    framegen_real_ended(r, submitted.displayTime, kept);
    return r;
}

}  // namespace simqvfr::layer
