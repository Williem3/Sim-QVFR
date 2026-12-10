// views4: composing the game's four views into the eyes' images, on D3D12 (D3D11: views4_d3d11.cpp), and submitting them.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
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
#include "xr.h"
#include "dev_build.h"
#include "layer/layer.h"
#include "layer/mirror.h"
#include "layer/views4_internal.h"

namespace simqvfr::layer {

// The composed eyes' size in the output (under quad.mutex), from the top left of each eye's half: the native eye at
// this frame's output scale (quad/output_density.h), or with the FOV crop its kept share (the same density over the
// cropped FOV). The crop ACE located its views with, so a live change follows ACE's frames (at most a frame apart).
XrExtent2Di views4_output_extent(const OutputDensity& d) {
    const double scale = std::max(1.0, d.scale);
    return {output_density_pixels(quad.nativeW, scale, quad.v4Crop.kept_width(), d.eyeW),
            output_density_pixels(quad.nativeH, scale, quad.v4Crop.kept_height(), d.eyeH)};
}

void views4_output_chain(OutputDensity& d, bool slicesAllowed) {
    d.slices = slicesAllowed && output_eyes_in_slices(quad.nativeW, quad.maxW);
    d.cap = output_density_cap(quad.nativeW, quad.nativeH, quad.maxW, quad.maxH,
                               experiment.outputDensityMax.load(std::memory_order_relaxed), d.slices);
    if (d.vramCap >= 1)
        d.cap = std::min(d.cap, d.vramCap);
    // The launch focus density: the focus views' size against the native eye over the box's share of the FOV.
    const Views4Layout& launch = experiment.views4Layout;
    double density = 1;
    if (experiment.focusFraction > 0)
        density = std::max(density, launch.focus / experiment.focusFraction);
    if (experiment.focus_y() > 0)
        density = std::max(density, launch.focusHeight / experiment.focus_y());
    const double want = std::clamp(std::max(density, d.target), 1.0, d.cap);
    d.chainScale = output_chain_scale(want, d.cap);
    d.eyeW = static_cast<uint32_t>(output_density_pixels(quad.nativeW, d.chainScale, 1, 0));
    d.eyeH = static_cast<uint32_t>(output_density_pixels(quad.nativeH, d.chainScale, 1, 0));
    // Both eyes side by side in the chain: each at most half its largest width (quad/output_density.h); in slices, the
    // whole width.
    d.eyeW = std::min(d.eyeW, output_eye_max_width(quad.maxW, d.slices));
    d.eyeH = std::min(d.eyeH, output_eye_max_height(quad.maxH));
    if (d.wanted <= 0)  // the first chain: the launch density until a composition measures it
        d.target = output_density_next(want, 1, d.cap);
    d.scale = std::min(d.target, d.chainScale);
}

void views4_output_density(OutputDensity& d, const char* who) {
    d.cap = output_density_cap(quad.nativeW, quad.nativeH, quad.maxW, quad.maxH,
                               experiment.outputDensityMax.load(std::memory_order_relaxed), d.slices);
    if (d.vramCap >= 1)
        d.cap = std::min(d.cap, d.vramCap);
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
    // composition a frame behind, its focus placed by an older gaze (focus lagging the eyes, 2026-11-02).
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

// Frame generation (layer/framegen_d3d12.cpp): output image `index`'s eyes as composed, and that it is the last.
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
// focus_layer_periphery_upscale as it applies (percent, 0 off): at least 100 (the same pass at 1x) with frame generation
// asked for, so the periphery is always in a chain of the layer's own and a generated frame can be warped in place into
// its next image (layer/framegen_d3d12.cpp), and with colour correction on (graded there), so the runtime never shows
// ACE's own ungraded periphery next to a graded focus.
static int periphery_upscale_percent() {
    if (experiment.focusLayerUpscale > 0)
        return experiment.focusLayerUpscale;
    return experiment.framegen || quad.layerGradeWanted ? 100 : 0;
}

bool replay_focus_layer(FocusImages* images, ID3D12Resource* focusImage, D3D12_RESOURCE_STATES focusState,
                        const EyeComposition (&eyes)[2], float eyeX, float eyeY) {
    if (!experiment.focusLayer || quad.focusFailed)
        return false;
    // The helmet stays two layers too: its own head-locked layer (views4_helmet_layer, the built-in look included).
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
        // display pixel (sharpened above 1.25), the alpha mode in its tens. Colour correction (d.color) kept only if the
        // periphery is graded this frame (below).
        const float edge = experiment.focusLayerEdge;
        const double boxTan = d.focusTan[1] - d.focusTan[0], outerTan = d.outerTan[1] - d.outerTan[0];
        const double displayPx = outerTan > 0 ? static_cast<double>(quad.nativeW) * boxTan / outerTan : 0;
        d.viewTan[0] = 1;
        d.viewTan[1] = edge;
        d.viewTan[2] = displayPx > 0 ? static_cast<float>(fw / displayPx) : 0;
        d.viewTan[3] = edge + 10.0f * static_cast<float>(alphaMode);
        std::memset(d.regionTan, 0, sizeof(d.regionTan));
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
        // Frame generation (framegen_d3d12_layer_view): the views as rendered (before even_rect's cut), what their
        // vectors cover.
        std::memcpy(quad.fgLayerEyes.outerTan[e], d.outerTan, sizeof(d.outerTan));
        std::memcpy(quad.fgLayerEyes.focusTan[e], d.focusTan, sizeof(d.focusTan));
        std::memcpy(quad.fgLayerEyes.rotation[e], eyes[e].rotation, sizeof(eyes[e].rotation));
    }
    quad.fgLayerEyes.feather = eyes[0].feather;
    quad.fgLayerEyes.focus = eyes[0].focusTan[1] > eyes[0].focusTan[0];
    quad.fgLayerAlpha = alphaMode;
    images->gpu_scope(true);
    // Modes 0-6 blend into the focus layer's edge from a copy of the periphery (FocusLayerPS's outerTex: ACE's image,
    // the live region per eye as composing reads it); 7-8 (the runtime's own blend, the default) need none. Ctrl+Alt+A
    // in a development build cycles them live, as for LMU and ACC.
    // The helmet's light (its layer, views4_helmet_layer) reads the periphery's copy too: made each frame it is on.
    const bool helmetLight = helmetSettings.on;
    bool outerOk = true;
    if (alphaMode < 7 || helmetLight)
        outerOk = quad.compositor.capture_outer(quad.appImages[quad.appAcquired]);
    if (helmetLight && !quad.layerHelmetLogged) {
        quad.layerHelmetLogged = true;
        logf("views4 d3d12: focus_layer: periphery copied for the helmet's light each frame (alpha mode %d, upscale %s)",
             alphaMode, periphery_upscale_percent() > 0 ? "on" : "off");
    }
    static int outerMode = -1;
    if (outerMode != (alphaMode < 7)) {
        outerMode = alphaMode < 7;
        logf("views4 d3d12: focus_layer: alpha mode %d: %s", alphaMode,
             alphaMode < 7 ? (outerOk ? "the periphery copied each frame for the edge's blend" : "the periphery's copy failed")
                           : "the focus alone (no periphery copy)");
    }
    images->gpu_scope(false);
    if (!outerOk) {
        next.ReleaseSwapchainImage(quad.focusChain, &release);
        return false;  // (this frame only: composed as without focus_layer)
    }
    // The periphery first, so the focus views are graded only when it was (colour correction: the two always match):
    // each eye's live region of ACE's image, packed from its left (the live periphery draws eye 1 at its region's width,
    // replay_probe's copies too).
    const D3D12_RESOURCE_DESC ad = quad.appImages[quad.appAcquired]->GetDesc();
    const int halfW = static_cast<int>(ad.Width / 2);
    const int lw = std::clamp(static_cast<int>(std::lround(halfW * eyeX)), 1, halfW);
    const int lh = std::clamp(static_cast<int>(std::lround(ad.Height * eyeY)), 1, static_cast<int>(ad.Height));
    for (int e = 0; e < 2; ++e)
        quad.layerOuterRect[e] = {{e * lw, 0}, {lw, lh}};
    quad.layerPeripheryOwn = false;
    // Colour correction: the periphery can't be ACE's own image (the runtime would show it ungraded), so it goes through
    // the upscale pass (at 1x unless focus_layer_periphery_upscale asks more), graded there (UpscalePS).
    quad.layerGradeWanted = eyes[0].color[0] > 0;
    bool graded = false;
    if (periphery_upscale_percent() > 0 && !quad.upFailed) {
        // focus_layer_periphery_upscale: the periphery enlarged by our pass into its own chain (made at xrEndFrame)
        const double k = periphery_upscale_percent() / 100.0;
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
                const bool up = (alphaMode < 7 || helmetLight ||
                                 quad.compositor.capture_outer(quad.appImages[quad.appAcquired])) &&
                                quad.compositor.draw_periphery_upscale(quad.upImages[upIndex], src, dst,
                                                                       quad.layerGradeWanted ? &eyes[0].color : nullptr);
                images->gpu_scope(false);
                next.ReleaseSwapchainImage(quad.upChain, &upRelease);
                if (up) {
                    quad.upLast = upIndex;  // frame generation: frame N's periphery
                    for (int e = 0; e < 2; ++e)
                        quad.layerOuterRect[e] = {{dst[e][0], 0}, {dst[e][2], dst[e][3]}};
                    quad.layerPeripheryOwn = true;
                    graded = quad.layerGradeWanted;
                    static bool said = false;
                    if (!said) {
                        said = true;
                        logf("views4 d3d12: focus_layer: the periphery enlarged %.2fx by our pass: %dx%d of ACE's image -> "
                             "%ux%u per eye (Catmull-Rom), submitted from our own chain%s",
                             k, lw, lh, uw, uh,
                             experiment.focusLayerUpscale > 0 ? ""
                                                              : " (1x: frame generation's in-place warp and/or "
                                                                "colour correction's grade)");
                    }
                }
            } else if (got == XR_SUCCESS) {
                next.ReleaseSwapchainImage(quad.upChain, &upRelease);
            }
        }
    }
    // Colour correction's state, logged when it changes (the trail for "the colours don't match / aren't applied").
    const int gradeState = !quad.layerGradeWanted ? 0 : graded ? 1 : quad.upFailed ? 3 : 2;
    if (gradeState != quad.layerGradeState) {
        quad.layerGradeState = gradeState;
        static const char* const kGradeSaid[] = {
            "off",
            "on: the periphery graded in our periphery pass, the focus views too",
            "on, not this frame: the periphery's chain isn't ready (made at xrEndFrame); neither layer graded till it is",
            "OFF for the session: the periphery's chain failed (see above); neither layer graded"};
        logf("views4 d3d12: focus_layer: colour correction %s", kGradeSaid[gradeState]);
    }
    if (!graded)
        for (EyeComposition& d : drawn)
            std::memset(d.color, 0, sizeof(d.color));
    images->gpu_scope(true);
    const bool ok = quad.compositor.draw_focus_layer(focusImage, focusState, quad.focusImages[index], drawn,
                                                     quad.layerFocusRect);
    images->gpu_scope(false);
    next.ReleaseSwapchainImage(quad.focusChain, &release);
    quad.focusLast = index;  // frame generation: frame N's focus layer
    if (!ok) {
        log_line("views4 d3d12: focus_layer: the focus layer failed; composed as without focus_layer from now on");
        quad.focusFailed = true;
        return false;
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
    // The heartbeat (every 600 layered frames, and on any change): what each layer is this frame, for a log-only check.
    {
        const char* periphery = quad.layerPeripheryOwn ? "our copy (upscale chain)" : "ACE's image";
        const char* helmetNow = !helmetSettings.on ? "off" : helmet_set().has_helmet_pieces() ? "pieces" : "built-in look";
        const int recordable = quad.layerPeripheryOwn && !quad.layerTurned ? 1 : 0;
        static std::string last;
        char key[160];
        std::snprintf(key, sizeof(key), "%s|%dx%d|%dx%d|%d|%s|%d", periphery, quad.layerOuterRect[0].extent.width,
                      quad.layerOuterRect[0].extent.height, quad.layerFocusRect[0][2], quad.layerFocusRect[0][3],
                      graded ? 1 : 0, helmetNow, recordable);
        if (key != last || quad.layered % 600 == 0) {
            last = key;
            logf("views4 d3d12: focus_layer: frame %llu: periphery %s %dx%d, focus %dx%d, graded %d, helmet %s, "
                 "framegen-recordable %d",
                 static_cast<unsigned long long>(quad.layered), periphery, quad.layerOuterRect[0].extent.width,
                 quad.layerOuterRect[0].extent.height, quad.layerFocusRect[0][2], quad.layerFocusRect[0][3],
                 graded ? 1 : 0, helmetNow, recordable);
        }
    }
    return true;
}

// P3, the API-level path (replay_compose): ACE renders only its two eyes (single-pass stereo); the replay probe has
// drawn both focus views into its own image. Each eye: the outer view is ACE's eye (its half of the image, over the
// FOV it was located with), the focus view the probe's image (its half), over the box centred on the eye's forward
// axis, unturned (the probe's replay renders it there). Composed into the output chain at native size, on ACE's queue.
void replay_compose() {
    quad.v4Composed = quad.v4Layered = false;
    if ((!quad.outChain && !quad.outDeferred) || quad.appAcquired >= quad.appImages.size() || !quad.v4FovValid)
        return;
    FocusImages* images = focus_images();
    if (!images)
        return;
    images->eye_allow(false);  // until this frame is composed: the uncomposed fallback shows ACE's whole image
    FocusImage focus;
    if (!images->focus_image(focus))
        return;  // no focus image yet: ACE's eyes go to the headset as they are
    ID3D12Resource* focusImage = focus.image;
    const D3D12_RESOURCE_STATES focusState = static_cast<D3D12_RESOURCE_STATES>(focus.state);
    const double box = focus.box, boxY = focus.boxY;
    const float (&gazeNdc)[2][2] = focus.offset;  // each eye's box centre off its forward axis, as this frame was drawn
    // The live periphery: the share of ACE's eye image this frame was drawn into (its top left).
    float eyeX = 1, eyeY = 1;
    images->eye_region(eyeX, eyeY);
    ID3D12Resource* app = quad.appImages[quad.appAcquired];
    EyeComposition eyes[2] = {};
    const HelmetSettings& helmet = helmetSettings;
    V4Helmet helmetFrame = views4_helmet_start(helmet);
    const XrExtent2Di extent = views4_output_extent(quad.outDensity);
    const double focusTexels = 0.5 * static_cast<double>(focusImage->GetDesc().Width);  // each eye's half
    for (int e = 0; e < 2; ++e) {
        EyeComposition& c = eyes[e];
        fov_tangents(quad.v4Fov[e], c.outerTan);
        double hw, hh;
        focus_extents(c.outerTan, box, boxY, hw, hh);
        // The box's centre: the gaze offset (the eye's NDC) in tangents of the FOV ACE rendered.
        const float cx = gazeNdc[e][0] * 0.5f * (c.outerTan[1] - c.outerTan[0]);
        const float cy = gazeNdc[e][1] * 0.5f * (c.outerTan[2] - c.outerTan[3]);
        const float focusTan[4] = {cx - static_cast<float>(hw), cx + static_cast<float>(hw), cy + static_cast<float>(hh),
                                   cy - static_cast<float>(hh)};
        std::memcpy(c.focusTan, focusTan, sizeof(focusTan));
        const XrQuaternionf none{0, 0, 0, 1};
        to_matrix(none, c.rotation);
        const float half[4] = {0.5f * static_cast<float>(e), 0, 0.5f, 1};
        const float outer[4] = {0.5f * static_cast<float>(e) * eyeX, 0, 0.5f * eyeX, eyeY};
        std::memcpy(c.outerSource, outer, sizeof(outer));
        std::memcpy(c.focusSource, half, sizeof(half));
        c.feather = static_cast<float>(experiment.feather);
        c.border = experiment.border ? 0.008f : 0.0f;
        std::memcpy(c.borderColor, experiment.borderColor, sizeof(c.borderColor));
        c.cornerRadius = static_cast<float>(experiment.cornerRadius);
        c.shape = experiment.focusShape.load();
        c.sharpness = static_cast<float>(experiment.sharpen.load(std::memory_order_relaxed)) / 100.0f;
        color_grade_constants(color_grade_from_bits(experiment.colorGrade.load(std::memory_order_relaxed)), c.color);
        quad.v4Extent[e] = extent;
        views4_helmet_eye(helmet, helmetFrame, e, c, quad.v4SubmitFov[e], quad.v4Extent[e], quad.outDensity, focusTexels);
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
    if (replay_focus_layer(images, focusImage, focusState, eyes, eyeX, eyeY)) {
        // Two layers this frame, nothing composed at native size; the helmet (pieces or built-in look) its own layer
        // over them, drawn inside our GPU scope (replay_probe's hooks must never take these draws for ACE's).
        images->gpu_scope(true);
        views4_helmet_layer(helmet, helmetFrame, eyes, nullptr, true);
        images->gpu_scope(false);
        return;
    }
    if (!quad.outChain) {
        // focus_layer without its output chain: made now only for a frame that must be composed (the focus layer failed
        // or is off); until its own swapchain is made (a frame or two), ACE's eyes go out as drawn. Its failure (low
        // video memory, quad.outFailed) leaves ACE's eyes as drawn, not tried again (logged).
        const bool compose = quad.focusFailed || !experiment.focusLayer;
        if (!compose || !quad_output_chain())
            return;
    }
    views4_output_density(quad.outDensity, "replay compose");
    uint32_t outIndex = 0;
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // Bounded (inside ACE's xrReleaseSwapchainImage, under quad.mutex): timed out, ACE's eyes go out uncomposed this
    // frame and the image, still acquired, is waited on again at the next.
    const XrResult waited =
        acquire_wait(quad.outChain, quad.outPending, kImageWaitNs, kImageWaitTries, outIndex, "replay compose: output image wait");
    if (waited != XR_SUCCESS) {
        quad_fail(waited == XR_TIMEOUT_EXPIRED ? "replay compose: output wait timed out"
                                               : "replay compose: output acquire failed");
        return;
    }
    if (outIndex >= quad.outImages.size()) {
        next.ReleaseSwapchainImage(quad.outChain, &release);
        quad_fail("replay compose: output acquire failed");
        return;
    }
    ID3D12Resource* out = quad.outImages[outIndex];
    images->gpu_scope(true);
    const bool ok = quad.compositor.capture_outer(app) && quad.compositor.compose(focusImage, out, eyes, focusState);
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
    next.ReleaseSwapchainImage(quad.outChain, &release);
    if (!ok) {
        quad_fail("replay compose failed");
        return;
    }
    quad.v4Composed = true;
    framegen_record(outIndex, eyes);
    images->eye_allow(true);
    images->gpu_scope(true);  // (the helmet layer's draws: ours, never ACE's to replay_probe's hooks)
    views4_helmet_layer(helmet, helmetFrame, eyes, nullptr);
    images->gpu_scope(false);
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
    if (!periphery_upscale_percent() || quad.upFailed || !quad.upWantW || !quad.upWantH)
        return;
    if (quad.upChain && quad.upWantW <= quad.upW && quad.upWantH <= quad.upH)
        return;
    if (quad.upChain) {
        quad.layerRetired.push_back({quad.upChain, 8});  // (frame generation's kept frame may still show it)
        quad.upChain = XR_NULL_HANDLE;
        quad.upImages.clear();
        quad.upPending = {};
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    // Sampled too: frame generation reads frame N's periphery from it (layer/framegen_d3d12.cpp).
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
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
    quad.upLast = UINT32_MAX;
    quad.upImages.clear();
    for (const auto& image : images)
        quad.upImages.push_back(image.texture);
    quad.upPending = {};
    quad.upW = quad.upWantW;
    quad.upH = quad.upWantH;
    logf("views4 d3d12: focus_layer: the periphery upscale's swapchain %p %ux%u (%u images)", static_cast<void*>(chain),
         info.width, info.height, count);
}

// The clean mirror's D3D12 copies on the game's queue (layer/mirror.cpp) as the layer's own GPU work, as the compositor's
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
        quad.layerRetired.push_back({quad.focusChain, 8});  // (frame generation's kept frame may still show it)
        quad.focusChain = XR_NULL_HANDLE;
        quad.focusImages.clear();
        quad.focusPending = {};
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    // Sampled too: frame generation reads frame N's focus layer from it (layer/framegen_d3d12.cpp).
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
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
    quad.focusLast = UINT32_MAX;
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
        if (swapchain == quad.appChain)
            replay_compose();  // reads ACE's image on its queue before the runtime gets it back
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

}  // namespace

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
        for (auto it = quad.layerRetired.begin(); it != quad.layerRetired.end();) {  // replaced chains, once unused
            if (--it->second <= 0) {
                next.DestroySwapchain(it->first);
                it = quad.layerRetired.erase(it);
            } else {
                ++it;
            }
        }
        replay_focus_chain(session);  // ACE: the focus views' swapchain, once replay_compose knows their size
        replay_upscale_chain(session);  // and the periphery upscale's (focus_layer_periphery_upscale)
    }
    std::vector<XrCompositionLayerProjection> projections;
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    projections.reserve(info->layerCount);
    views.reserve(info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layers[i]);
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
                // Frame generation (framegen_d3d12_layer_view): this frame's two layers, both in chains of the layer's
                // own (the periphery's only through the upscale pass: else not warped, frame N's two layers repeated).
                quad.fgLayerFrame = quad.layerPeripheryOwn && !quad.layerTurned ? endFrames : 0;
                if (experiment.focusLayer == 2)
                    views4_focus_quads(focusViews, focusLayer.layerFlags, proj->space, focusQuads);
                if (quad.traceFrames > 0) {
                    --quad.traceFrames;
                    layer_trace(proj, copy.data(), focusViews, focusLayer.layerFlags, info->displayTime, true);
                }
                // The helmet's own layer over both (pieces or the built-in look; inserted above the focus layer).
                views4_helmet_submit(session, static_cast<int>(i), helmetLayers, helmetCount, helmetAfter);
                continue;
            }
        }
        if ((experiment.views4Compose || experiment.replayCompose) && proj->viewCount == 2) {
            std::lock_guard guard(quad.mutex);
            if (quad.v4Composed && proj->views[0].subImage.swapchain == quad.appChain) {
                // The composed output (at its density's size), with ACE's own pose and FOV for each eye.
                quad.v4Composed = false;
                quad.fgSubmitted = quad.fgLast;  // frame generation: this frame's image (framegen_d3d12.cpp)
                quad.fgSubmittedFrame = endFrames;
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
        }
        if (experiment.replayCompose)
            continue;  // the API-level path: not composed this frame (no focus image yet): ACE's eyes as they are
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
                                           info->displayTime);
            }
            d3d11_compose_timer_end();
            if (composed) {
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
        game->qvfr_latest_frame(latest);  // the rendered sizes (live resolution)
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
        if (!gameLayout)
            continue;
        if (proj->viewCount == 2 && game->qvfr_eye_columns() && game->qvfr_wants_game_image())
            v4d3d11_game_image(proj, layout);
        bool composedColumns = false, layeredColumns = false;
        if (experiment.views4ComposeD3D11 && proj->viewCount == 2 && game->qvfr_eye_columns()) {
            d3d11_compose_timer_begin();
            // focus_layer: the periphery as the game's eye views (their regions of its image), the focus views a layer
            // of their own over them; nothing composed at the output's size (v4d3d11_compose, v4d3d11_layered).
            composedColumns = v4d3d11_compose(session, proj, copy, focusAfter < 0 ? &focusViews : nullptr,
                                              &layeredColumns, info->displayTime);
            d3d11_compose_timer_end();
        }
        if (composedColumns) {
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
    framegen_real_ended(r, submitted.displayTime, kept);
    return r;
}

}  // namespace simqvfr::layer
