// DLAA at the API level (dlss_views.h).
// This part: the public calls (start, jitter, after resolve, live changes, shutdown, frame end).
#include "../dlss_views.h"
#include "state.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../../log.h"
#include "../d3d11_state.h"
#include "../dlss_math.h"
#include "../fsr_upscale.h"
#include "../ngx_dlss.h"
#include "../nvof_flow.h"
#include "../nr_views.h"
#include "../upscaler_owner.h"

namespace simqvfr {
namespace {

// The pass's view and projection, from the game (dlss_set_matrices): a rigid view and a projection of the shape.
bool pass_matrices(int eye, M4& view, M4& projection) {
    float v[16], p[16];
    if (!d.matrices || !d.matrices(eye, v, p))
        return false;
    view = dlss::from_floats(v);
    projection = dlss::from_floats(p);
    return dlss::projection(projection) && dlss::rigid(view);
}

// Runs `f` on the way out of a scope.
template <class F> struct OnExit {
    F f;
    ~OnExit() { f(); }
};
template <class F> OnExit(F) -> OnExit<F>;

}  // namespace

void dlss_start(const DlssRun& run) {
    {
        std::lock_guard guard(d.mutex);
        d.livePending = false;
    }
    d.cfg = run;
    d.off = d.focusSrOff = false;
    // The glow trail's study: the cycle's steps a whole number of its 90-frame windows.
    if (d.cfg.glowTrailCycle > 0)
        d.cfg.glowTrailCycle = (std::max)(90, (d.cfg.glowTrailCycle + 89) / 90 * 90);
    if (run.views && d.cfg.glowTrailCycle > 0)
        say("glow A/B cycle: %d frames a step (counted on track): A Off, B High as it ships; whatever light_glow says",
            d.cfg.glowTrailCycle);
    d.cfg.focusScale = (std::max)(33, (std::min)(100, run.focusScale));
    // The jitter's sequence: as long as the smallest render asks (the eyes and the focus views share its phase).
    d.phases = d.cfg.views >= 2 ? dlss::jitter_phases(d.cfg.focusScale / 100.0) : dlss::kJitterPhases;
    if (run.views && !ngx::built_in() && !(fsr::built_in() && (run.upscaler == 1 || run.fsrWhereNoDlss))) {
        say("asked for, but this build has no NGX SDK (CMake: NGX_SDK_DIR): off");
        d.cfg.views = 0;
    }
    if (run.views && (run.upscaler == 1 || run.fsrWhereNoDlss) && !fsr::built_in()) {
        say("AMD FSR asked for, but this build has no FSR SDK (CMake: FFX_SDK_DIR): DLSS instead");
        d.cfg.upscaler = 0;
        d.cfg.fsrWhereNoDlss = false;
    }
    d.backend = d.ready ? d.backend : -1;
    // Frame generation's vectors with DLSS off: the eyes run for them alone (no upscaler, no jitter).
    d.jitterAsked = run.jitter;
    d.vectorsOnly = d.cfg.framegenVectors && !d.cfg.views;
    if (d.vectorsOnly) {
        d.cfg.views = 2;  // the eyes and their focus views (the warp takes the focus views' own vectors in their box)
        d.cfg.focusScale = 100;  // drawn at their size: no upscaler to bring a smaller render up
        d.cfg.jitter = false;
        d.cfg.gate = false;
        say("frame generation's vectors with DLSS off: the eyes' and the focus views' depth and vectors alone (no upscaler, "
            "no jitter, the focus views at their size; the car's "
            "box %s, moving objects and the optical flow as with DLSS)",
            d.cfg.car ? "on" : "off");
    } else if (d.cfg.framegenVectors) {
        say("frame generation's vectors: from DLSS's own (the head's motion taken out)");
    }
    char focusMode[160] = "";
    if (d.cfg.views >= 2 && d.cfg.focusScale < 100)
        std::snprintf(focusMode, sizeof(focusMode), ", DLSS %s on the focus views (drawn at %d%% of their size each way, "
                      "upscaled)", dlss::focus_mode_name(d.cfg.focusScale), d.cfg.focusScale);
    else if (d.cfg.views >= 2)
        std::snprintf(focusMode, sizeof(focusMode), " and the focus views");
    if (d.cfg.views && !d.vectorsOnly)
        say("DLAA on the eyes%s after each eye pass's scene (its multisample resolve, or with MSAA off "
                      "before the post-processing reads it) (jitter %s, vectors %s, depth "
                      "%s, the car %s: a box %.2f m left, %.2f right, %.2f down, %.2f up, %.2f front, %.2f back of the "
                      "head%s%s; presets: the eyes %s, the focus views %s)",
                      focusMode, d.cfg.jitter ? "on" : "off",
                      d.cfg.vectors ? "from depth" : "zero", d.cfg.depthReversed ? "reversed" : "0 near",
                      d.cfg.car ? "on" : "off", d.cfg.carBox[0], d.cfg.carBox[1], d.cfg.carBox[2], d.cfg.carBox[3],
                      d.cfg.carBox[4], d.cfg.carBox[5], d.cfg.viewInverse ? ", view matrix inverted" : "",
                      d.cfg.gate ? ", gate on" : "",
                      dlss::preset_name(d.cfg.eyePreset >= 0 ? d.cfg.eyePreset : d.cfg.preset), dlss::preset_name(d.cfg.preset));
    {  // NVIDIA's optical flow beside the reprojection (nvof_flow.h)
        flow::Config fc;
        static std::string flowTag;  // the log's prefix, kept for the module ("lmu dlss flow")
        flowTag = std::string(log_tag()) + " flow";
        fc.tag = flowTag.c_str();
        fc.mode = d.cfg.views && d.cfg.vectors ? run.flow : 0;
        if (fc.mode && !flow::built_in()) {
            say("the optical flow asked for, but this build has no Optical Flow SDK (CMake: NVOF_SDK_DIR): off");
            fc.mode = 0;
        }
        fc.downscale = run.flowDownscale;
        fc.perf = run.flowPerf;
        fc.grid = run.flowGrid;
        fc.hints = run.flowHints;
        fc.nearM = run.flowNearM;
        fc.thresholdPx = run.flowThresholdPx;
        fc.maxCost = run.flowMaxCost;
        fc.diag = run.flowDiag;
        flow::configure(fc);
        if (fc.mode)
            say("the vectors with NVIDIA's optical flow: %s (input 1/%d, %s, grid %d, hints %s; hybrid: beyond %.2f m, "
                "%.1f px apart, cost up to %d)",
                fc.mode == 2 ? "the flow alone (a comparison)" : "hybrid, the flow where something moves on its own",
                fc.downscale, fc.perf == 0 ? "slow" : fc.perf == 1 ? "medium" : "fast", fc.grid, fc.hints ? "on" : "off",
                fc.nearM, fc.thresholdPx, fc.maxCost);
    }
    if (d.cfg.views && (d.cfg.upscaler == 1 || d.cfg.fsrWhereNoDlss))
        say("the upscaler: %s (AMD's provider: %s)",
            d.cfg.upscaler == 1 ? "AMD FSR" : "NVIDIA DLSS, AMD FSR where DLSS can't run (not an NVIDIA GPU, or NGX refuses)",
            d.cfg.fsrProvider == 3 ? "the newest FSR 3.x" : "the newest it offers");
}

bool dlss_wanted() { return d.cfg.views > 0 && !d.off; }

void dlss_jitter_views(XrView* views, uint32_t count) {
    if (!dlss_wanted() || !views || count < 2)
        return;
    std::lock_guard guard(d.mutex);
    for (int e = 0; e < 2; ++e) {  // the eyes in the tracking space: the car's vectors (the head's motion alone)
        const XrQuaternionf& o = views[e].pose.orientation;
        d.pose[e] = views[e].pose;
        d.poseValid[e] = std::fabs(o.x * o.x + o.y * o.y + o.z * o.z + o.w * o.w - 1.0f) < 0.01f;
    }
    d.eye[0].on = d.eye[1].on = false;
    if (!d.cfg.jitter || d.jitterDead || !d.lastFrameOk)
        return;
    ++d.phase;
    double sx, sy;
    dlss::jitter_pixels(d.phase, sx, sy, d.phases);
    for (int e = 0; e < 2; ++e) {
        if (!d.eyeW[e] || !d.eyeH[e])
            continue;
        Jitter j;
        j.on = true;
        j.sx = sx;
        j.sy = sy;
        dlss::clip_shift_for(sx, sy, d.eyeW[e], d.eyeH[e], j.cx, j.cy);
        XrFovf& fov = views[e].fov;
        dlss::Tangents t{std::tan(fov.angleLeft), std::tan(fov.angleRight), std::tan(fov.angleDown), std::tan(fov.angleUp)};
        dlss::shift_tangents(t, j.cx, j.cy);
        fov.angleLeft = static_cast<float>(std::atan(t.left));
        fov.angleRight = static_cast<float>(std::atan(t.right));
        fov.angleDown = static_cast<float>(std::atan(t.down));
        fov.angleUp = static_cast<float>(std::atan(t.up));
        d.eye[e] = j;
    }
}

double dlss_focus_scale() {
    if (!dlss_wanted() || !d.ready || d.cfg.views < 2 || d.cfg.focusScale >= 100 || d.focusSrOff)
        return 1.0;
    return d.cfg.focusScale / 100.0;
}

void dlss_focus_jitter(int eye, unsigned focusWidth, unsigned focusHeight, float& b, float& dd) {
    if (eye < 0 || eye > 1)
        return;
    std::lock_guard guard(d.mutex);
    d.focus[eye].on = false;
    if (!dlss_wanted() || d.cfg.views < 2 || !d.cfg.jitter || d.jitterDead || !d.lastFrameOk || !d.focusOk[eye] ||
        !focusWidth || !focusHeight)
        return;
    Jitter j;
    j.on = true;
    dlss::jitter_pixels(d.phase, j.sx, j.sy, d.phases);
    dlss::clip_shift_for(j.sx, j.sy, focusWidth, focusHeight, j.cx, j.cy);
    b += static_cast<float>(j.cx);
    dd += static_cast<float>(j.cy);
    d.focus[eye] = j;
}

bool dlss_mip_bias(int eye, float& focus, float& eyeBias) {
    focus = eyeBias = 0;
    if (eye < 0 || eye > 1 || !dlss_wanted() || d.vectorsOnly || d.cfg.textureSharpening <= 0)
        return false;
    const double scale = dlss_focus_scale();  // render over output: 1 under DLAA
    std::lock_guard guard(d.mutex);
    if (d.cfg.views >= 2 && d.focusOk[eye])
        focus = static_cast<float>(std::log2(scale) - 1.0);
    if (d.cfg.textureSharpening >= 2 && d.lastFrameOk)
        eyeBias = -1.0f;
    return focus != 0 || eyeBias != 0;
}

bool dlss_eye_clip_shift(int eye, double& cx, double& cy) {
    cx = cy = 0;
    if (eye < 0 || eye > 1 || !dlss_wanted())
        return false;
    std::lock_guard guard(d.mutex);
    if (!d.eye[eye].on)
        return false;
    cx = d.eye[eye].cx * d.sign[0];
    cy = d.eye[eye].cy * d.sign[1];
    return true;
}

void dlss_after_resolve(ID3D11DeviceContext* context, ID3D11Resource* resolved, ID3D11DepthStencilView* depth,
                        const DlssPass& pass) {
    if (!context || !resolved || pass.eye < 0 || pass.eye > 1 || !pass.eyeWidth || !pass.eyeHeight)
        return;
    // The focus view's size, and what it was drawn at (smaller: super resolution). Drawn smaller, it is upscaled here or,
    // on any way out without that, stretched (the region would otherwise hold a small image in its corner).
    const unsigned fw = pass.focusWidth, fh = pass.focusHeight;
    const unsigned rw = pass.focusRenderWidth ? (std::min)(pass.focusRenderWidth, fw) : fw;
    const unsigned rh = pass.focusRenderHeight ? (std::min)(pass.focusRenderHeight, fh) : fh;
    bool focusLeft = pass.focus && fw && fh && (rw < fw || rh < fh);
    const OnExit stretchLeft{[&] {
        if (focusLeft)
            stretch_focus(context, resolved, pass.eyeWidth, rw, rh, fw, fh);
    }};
    // Whether DLSS processed the eye and its focus view this frame, noted on every way out: the next frame's jitter
    // goes only to views it processed (dlss_frame_end), so a view left as drawn (its feature refused, an evaluation
    // failed) never shows the jitter as a shake.
    bool eyeDone = false, focusDone = false;
    const OnExit noteDone{[&] {
        d.evaluated[pass.eye] = eyeDone;
        d.focusEvaluated[pass.eye] = focusDone;
    }};
    if (!dlss_wanted())
        return;
    flow::begin_pass(pass.eye);  // the eye's flow not made yet this frame (its focus view takes it only once it is)
    if (!d.ready && !initialize(context))
        return;
    if (!start_backend())  // the upscaler asked for (a live change may have switched it)
        return;
    ComPtr<ID3D11Texture2D> scene;
    if (FAILED(resolved->QueryInterface(IID_PPV_ARGS(&scene))))
        return;
    D3D11_TEXTURE2D_DESC sd;
    scene->GetDesc(&sd);
    unsigned depthW = 0, depthH = 0;
    if (!depth_view(depth, depthW, depthH)) {
        if (!depth && !d.depthRefusedLogged) {
            d.depthRefusedLogged = true;
            say("no depth target was bound with the pass's scene");
        }
        ++d.failures;
        return;
    }
    M4 view, projection;
    if (!pass_matrices(pass.eye, view, projection)) {
        // A pass without them is left as drawn; only a run of them is the game's way (a game that never gives them).
        ++d.failures;
        if (++d.matricesMissing[pass.eye & 1] >= kMatricesMissingLimit)
            give_up("the game's view and projection for the pass aren't a rigid view and a projection (its log lines say "
                    "more)");
        return;
    }
    d.matricesMissing[pass.eye & 1] = 0;
    Jitter eyeJitter, focusJitter;
    XrPosef pose{};
    bool poseValid = false;
    {
        std::lock_guard guard(d.mutex);
        d.eyeW[pass.eye] = pass.eyeWidth;
        d.eyeH[pass.eye] = pass.eyeHeight;
        eyeJitter = d.eye[pass.eye];
        focusJitter = d.focus[pass.eye];
        pose = d.pose[pass.eye];
        poseValid = d.poseValid[pass.eye];
    }
    if (pass.jitterGiven) {  // the game's side knows what the views were drawn with (DlssPass::jitterGiven)
        const auto given = [](const double (&px)[2], unsigned w, unsigned h) {
            Jitter j;
            j.on = true;
            j.sx = px[0];
            j.sy = px[1];
            dlss::clip_shift_for(j.sx, j.sy, w ? w : 1, h ? h : 1, j.cx, j.cy);
            return j;
        };
        eyeJitter = given(pass.eyeJitter, pass.eyeWidth, pass.eyeHeight);
        focusJitter = given(pass.focusJitter, rw, rh);
    } else {
        note_projection(pass.eye, projection, eyeJitter);
        // The eye's jitter as it reached the projection (the game's sign for the located FOV; the focus view's is ours).
        eyeJitter.sx *= d.sign[0];
        eyeJitter.cx *= d.sign[0];
        eyeJitter.sy *= d.sign[1];
        eyeJitter.cy *= d.sign[1];
    }
    // The game's matrix is world -> view as given (LMU's: run 3's gate; DlssRun::viewInverse: the camera's world matrix).
    if (d.cfg.viewInverse) {
        M4 viewInverse;
        if (!dlss::invert(view, viewInverse))
            return;
        view = viewInverse;
    }
    // The scene's depth: reversed (the eye's projection with its depth turned round) unless told otherwise.
    const bool inverted = d.cfg.depthReversed;
    const M4 used = inverted ? dlss::reversed_depth(projection) : projection;
    const double depthTerms[2] = {used[10], used[14]};  // depth = m10 + m14 / distance (w = z)
    // FSR's camera: the planes from the depth terms, the vertical FOV from the eye's y scale (the focus view's through
    // its remap). NGX takes none of it.
    Camera eyeCamera, focusCamera;
    {
        double nearM = 0, farM = 0;
        bool infinite = false;
        if (dlss::near_far(depthTerms[0], depthTerms[1], nearM, farM, infinite)) {
            eyeCamera.nearM = focusCamera.nearM = static_cast<float>(nearM);
            eyeCamera.farM = focusCamera.farM = static_cast<float>(farM);
            d.cameraInfinite = infinite;
        }
        eyeCamera.fovY = static_cast<float>(dlss::vertical_fov(projection[5]));
        focusCamera.fovY = static_cast<float>(dlss::vertical_fov(projection[5], pass.remap[2]));
    }
    // Two ways a pixel got here from the frame before: with the world (the game's view matrix: the car's travel and
    // the head's motion), and with the player's seat (the eye's pose in the tracking space: the head's motion alone).
    // What lies in the car's box about the head takes the second (the shader tests each pixel's place in the tracking
    // space).
    CarTest car;
    car.on = poseValid && d.cfg.car;
    M4 head = view;
    if (car.on) {
        const double q[4] = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
        const double t[3] = {pose.position.x, pose.position.y, pose.position.z};
        head = dlss::head_view(q, t);
        for (int i = 0; i < 3; ++i)
            car.head[i] = t[i];
    }
    const M4 vp[2] = {dlss::mul(view, used), dlss::mul(head, used)};
    const bool room = pass.eyeWidth <= sd.Width && pass.eyeHeight <= sd.Height && pass.eyeWidth <= depthW &&
                      pass.eyeHeight <= depthH;
    // The focus view: its region in the scene (DLSS's output), what it was drawn at in the depth.
    const bool focus = d.cfg.views >= 2 && pass.focus && fw && fh && pass.eyeWidth + fw <= sd.Width && fh <= sd.Height &&
                       pass.eyeWidth + rw <= depthW && rh <= depthH;
    if (!room) {
        ++d.failures;
        return;
    }
    // The depth the vectors and DLSS read: the copy made before the pass's transparents wrote theirs, where this pass
    // made it of this depth target and over both views' parts; else the depth target as it is now.
    State::DepthCopy& dc = d.copy;
    const unsigned copyW = pass.eyeWidth + (focus ? rw : 0), copyH = (std::max)(pass.eyeHeight, focus ? rh : 0u);
    const bool copied = pass.depthCopied && dc.srv && dc.source == d.depthFor && dc.w >= copyW && dc.h >= copyH;
    const bool readCopy = copied && pass.depthCopyRead;
    d.depthIn = readCopy ? dc.srv.Get() : d.depthSrv.Get();
    d.depthInMs = !readCopy && d.depthMs;
    dc.used += readCopy ? 1 : 0;
    dc.measured += copied && !readCopy ? 1 : 0;
    if (!d.firstLogged) {
        d.firstLogged = true;
        char drawn[64] = "";
        if (focus && (rw < fw || rh < fh))
            std::snprintf(drawn, sizeof(drawn), " (drawn at %ux%u of its %ux%u)", rw, rh, fw, fh);
        say("first pass: eye %d %ux%u%s%s in a %ux%u scene (format %d), depth %ux%u x%s", pass.eye,
                      pass.eyeWidth, pass.eyeHeight, focus ? " with its focus view beside" : "", drawn, sd.Width, sd.Height,
                      static_cast<int>(sd.Format), depthW, depthH, d.depthMs ? "multisample" : "1");
    }

    const D3D11StateGuard guard(context, full_state());  // the game's state back when this returns
    // A plain pipeline for our draws: the game's other stages, states and scissors out of the way.
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);

    if (copied && d.cfg.depthMeasure)  // the copy as made, against the depth at the pass's end
        measure_depth(context, pass.eye, pass.eyeWidth, pass.eyeHeight, focus ? rw : 0, focus ? rh : 0, depthTerms);
    if (readCopy && d.cfg.depthCopyNear > 0) {  // the copy only where what was drawn over it is near
        Constants k{};
        k.extra[3] = static_cast<float>(depthTerms[0] + depthTerms[1] / d.cfg.depthCopyNear);
        context->UpdateSubresource(d.constants.Get(), 0, nullptr, &k, 0, 0);
        context->OMSetRenderTargets(1, dc.rtv.GetAddressOf(), nullptr);
        context->PSSetShaderResources(0, 1, d.depthSrv.GetAddressOf());
        draw_triangle(context, d.depthMs ? d.keepFarMs.Get() : d.keepFarSs.Get(), copyW, copyH);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(0, 1, &none);
        context->OMSetRenderTargets(0, nullptr, nullptr);
    }

    {  // the eye: rendered with its jitter; without it the clip shift is taken off
        const M4 off = dlss::clip_shift(eyeJitter.on ? -eyeJitter.cx : 0, eyeJitter.on ? -eyeJitter.cy : 0);
        const M4 unjittered[2] = {dlss::mul(vp[0], off), dlss::mul(vp[1], off)};
        eyeDone = run_view(context, resolved, sd.Format, pass.eye, 0, 0, pass.eyeWidth, pass.eyeHeight, pass.eyeWidth,
                           pass.eyeHeight, vp, unjittered, eyeJitter, eyeJitter.cx, eyeJitter.cy, inverted, depthTerms, car,
                           pass, eyeCamera);
    }
    if (focus && !d.off) {  // the focus view: the eye's clip through its remap (which carries its own jitter)
        const M4 remap = dlss::clip_remap_matrix(pass.remap[0], pass.remap[1], pass.remap[2], pass.remap[3]);
        const M4 plain = dlss::clip_remap_matrix(pass.remap[0], pass.remap[1] - (focusJitter.on ? focusJitter.cx : 0),
                                                 pass.remap[2], pass.remap[3] - (focusJitter.on ? focusJitter.cy : 0));
        const M4 rendered[2] = {dlss::mul(vp[0], remap), dlss::mul(vp[1], remap)};
        const M4 unjittered[2] = {dlss::mul(vp[0], plain), dlss::mul(vp[1], plain)};
        // A band of its rows (DlssPass::focusBandTop): DLAA (not super resolution), NGX, a band smaller than the view.
        const unsigned bandH = pass.focusBandHeight;
        const bool band = bandH && bandH < fh && rw == fw && rh == fh && d.backend == 0;
        if (band) {
            const unsigned top = (std::min)(pass.focusBandTop, fh - bandH);
            focusDone = run_view(context, resolved, sd.Format, 4 + pass.eye, pass.eyeWidth, top, fw, bandH, fw, bandH,
                                 rendered, unjittered, focusJitter, focusJitter.cx, focusJitter.cy, inverted, depthTerms,
                                 car, pass, focusCamera, fh, pass.remap);
            // The other rows: the eye's image as DLSS made it (both unjittered: the focus view's clip from the eye's
            // as rendered is the remap with the eye's jitter and without its own).
            const double plainRemap[4] = {
                pass.remap[0], pass.remap[0] * (eyeJitter.on ? eyeJitter.cx : 0) + pass.remap[1] - (focusJitter.on ? focusJitter.cx : 0),
                pass.remap[2], pass.remap[2] * (eyeJitter.on ? eyeJitter.cy : 0) + pass.remap[3] - (focusJitter.on ? focusJitter.cy : 0)};
            if (focusDone && eyeDone &&
                band_outside(context, resolved, sd.Format, pass.eyeWidth, pass.eyeHeight, pass.eyeWidth, fw, fh, top, bandH,
                             plainRemap, pass)) {
                ++d.bands;
                d.bandShare += static_cast<double>(bandH) / fh;
                d.composed += pass.focusKeep ? 1 : 0;
            } else {
                ++d.bandFallbacks;
            }
        } else {
            focusDone = run_view(context, resolved, sd.Format, 2 + pass.eye, pass.eyeWidth, 0, rw, rh, fw, fh, rendered,
                                 unjittered, focusJitter, focusJitter.cx, focusJitter.cy, inverted, depthTerms, car, pass,
                                 focusCamera, 0, pass.remap);
            // What the game didn't draw at full quality: the eye's image as DLSS made it (DLAA, NGX: as the band).
            if (pass.focusKeep && focusDone && eyeDone && rw == fw && rh == fh && d.backend == 0) {
                const double plainRemap[4] = {
                    pass.remap[0], pass.remap[0] * (eyeJitter.on ? eyeJitter.cx : 0) + pass.remap[1] - (focusJitter.on ? focusJitter.cx : 0),
                    pass.remap[2], pass.remap[2] * (eyeJitter.on ? eyeJitter.cy : 0) + pass.remap[3] - (focusJitter.on ? focusJitter.cy : 0)};
                if (band_outside(context, resolved, sd.Format, pass.eyeWidth, pass.eyeHeight, pass.eyeWidth, fw, fh, 0, 0,
                                 plainRemap, pass))
                    ++d.composed;
                else
                    ++d.bandFallbacks;
            }
        }
        if (focusDone)
            focusLeft = false;
    }
    d.jitteredFrames += eyeJitter.on && pass.eye == 0 ? 1 : 0;
}

int dlss_release_views() {
    int released = 0;
    for (Slot& s : d.slots) {
        released += s.feature || s.fsrView ? 1 : 0;
        release_slot(s);
    }
    d.copy = State::DepthCopy{};  // the depth's copy before the transparents, made again at its next pass
    flow::release_views();        // the optical flow's sessions, made again at the next pass
    std::lock_guard guard(d.mutex);  // the jitter reads these on xrLocateViews' thread
    d.lastFrameOk = false;
    d.focusOk[0] = d.focusOk[1] = false;
    d.evaluated[0] = d.evaluated[1] = d.focusEvaluated[0] = d.focusEvaluated[1] = false;
    return released;
}

void dlss_shutdown() {
    nr_shutdown();  // its features and its views of this device first
    if (!d.device) {
        upscaler_owner::release(upscaler_owner::kDlssViews);
        return;
    }
    for (Slot& s : d.slots)
        release_slot(s);
    d.marks.release();
    for (auto& t : d.marksTrue) t.Reset();
    for (auto& f : d.marksTrueFailed) f[0] = f[1] = 0;
    flow::shutdown();  // the optical flow's sessions and its views of this device
    if (d.ready && upscaler_owner::holder() != upscaler_owner::kService) {  // never the service's
        ngx::shutdown(d.device.Get());  // each only if it started
        ComPtr<ID3D11DeviceContext> context;
        d.device->GetImmediateContext(&context);
        fsr::shutdown(context.Get());
    }
    upscaler_owner::release(upscaler_owner::kDlssViews);
    d.ready = false;
    d.backend = -1;
    d.fsrProviderNamed = false;
    d.ngxRefused = false;
    d.depthFor = nullptr;
    d.depthSrv.Reset();
    d.depthIn = nullptr;
    d.copy = State::DepthCopy{};
    d.vectorsCopyMs.Reset();
    d.depthCopyMs.Reset();
    d.depthCopySs.Reset();
    d.measureMs.Reset();
    d.measureSs.Reset();
    d.keepFarMs.Reset();
    d.keepFarSs.Reset();
    d.vs.Reset();
    d.vectorsMs.Reset();
    d.vectorsSs.Reset();
    d.framegenVectors.Reset();
    d.check.Reset();
    d.stretch.Reset();
    d.bandOutside.Reset();
    d.bandBlend.Reset();
    d.bandScene = nullptr;
    d.bandSceneRtv.Reset();
    d.bandIn.Reset();
    d.bandOut.Reset();
    d.bandSrv.Reset();
    d.bandRtv.Reset();
    std::memset(d.bandSize, 0, sizeof(d.bandSize));
    d.stretchIn.Reset();
    d.stretchOut.Reset();
    d.stretchSrv.Reset();
    d.stretchRtv.Reset();
    std::memset(d.stretchSize, 0, sizeof(d.stretchSize));
    d.constants.Reset();
    d.linearClamp.Reset();
    d.highlights.Reset();
    d.highlightsRefused = false;
    d.knee.Reset();
    d.trailMaskMs.Reset();
    d.trailMaskSs.Reset();
    d.trailMeasure.Reset();
    d.sceneMeter.Reset();
    d.gtMeter.Reset();
    d.gtMeterUav.Reset();
    for (int i = 0; i < kGtMeterReads; ++i) {
        d.gtMeterRead[i].Reset();
        d.gtMeterPending[i] = false;
    }
    d.gtMeterAt = 0;
    d.gtMeterHave = false;
    d.gtLogMean = 0;
    d.gtStudyFrames = 0;
    d.gtFrameRan = false;
    d.gtWindowLogMean = d.gtWindowScale = d.gtWindowKnee = 0;
    d.gtWindowFrames = 0;
    d.gtWindowBloomDrawn = d.gtWindowBloomFinal = d.gtWindowBloomChange = 0;
    d.gtLastBloomFinal = -1;
    d.gtWindowBloomFrames = 0;
    d.gtShadersTried = d.gtShadersOk = false;
    d.gtSums.Reset();
    d.gtSumsUav.Reset();
    for (int i = 0; i < 3; ++i) {
        d.gtSumsRead[i].Reset();
        d.gtReadStep[i] = -1;
        d.gtReadPending[i] = false;
        d.gtReadViews[i] = 0;
    }
    d.gtWindow = 0;
    d.gtLastStep = -1;
    d.gtWindowViews = 0;
    d.gtWindowStep = -1;
    for (int i = 0; i < 4; ++i) {
        d.checkTarget[i].Reset();
        d.checkRead[i].Reset();
        d.checkRtv[i].Reset();
    }
    d.device.Reset();
    {
        std::lock_guard guard(d.mutex);
        d.lastFrameOk = false;
        d.focusOk[0] = d.focusOk[1] = false;
        d.eye[0] = d.eye[1] = d.focus[0] = d.focus[1] = Jitter{};
    }
    d.firstLogged = false;
    say("shut down (features released, NGX and FSR stopped)");
}

void dlss_set_matrices(PassMatricesFn fn) { d.matrices = fn; }

bool dlss_vectors_for_checks(ID3D11DeviceContext* context, int index, std::vector<float>& xy, unsigned& width,
                             unsigned& height) {
    if (!context || index < 0 || index >= static_cast<int>(std::size(d.slots)) || !d.slots[index].vectors)
        return false;
    ID3D11Texture2D* vectors = d.slots[index].vectors.Get();
    D3D11_TEXTURE2D_DESC t;
    vectors->GetDesc(&t);
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    t.MiscFlags = 0;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&t, nullptr, &staging)))
        return false;
    context->CopyResource(staging.Get(), vectors);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    const auto half = [](uint16_t v) {  // R16G16_FLOAT
        const uint32_t sign = v >> 15, exponent = (v >> 10) & 0x1f, mantissa = v & 0x3ff;
        const float f = exponent == 0    ? std::ldexp(static_cast<float>(mantissa), -24)
                        : exponent == 31 ? 0.0f
                                         : std::ldexp(static_cast<float>(mantissa | 0x400), static_cast<int>(exponent) - 25);
        return sign ? -f : f;
    };
    width = t.Width;
    height = t.Height;
    xy.resize(static_cast<size_t>(width) * height * 2);
    for (unsigned y = 0; y < height; ++y) {
        const auto* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
        for (unsigned x = 0; x < width * 2; ++x)
            xy[static_cast<size_t>(y) * width * 2 + x] = half(row[x]);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

void dlss_live(const DlssLive& live) {
    std::lock_guard guard(d.mutex);
    d.live = live;
    d.livePending = true;
    d.liveAt = std::chrono::steady_clock::now();
    ++d.liveChanges;
}

namespace {

// A change that makes features again (each 40-70 ms on the render thread, two per change) waits until the settings
// have held this long: stepping through the quality modes in the headset menu makes one set, not one per step (run 26a:
// two changes a second apart, ~120 ms each).
auto kLiveSettle = std::chrono::milliseconds(500);

// Does `l` make features again (or release them)?
// The views a live setting asks for: the eyes and the focus views, or (DLSS off) the eyes for frame generation's
// vectors alone (DlssRun::framegenVectors), or none.
int live_views(const DlssLive& l) { return l.on || d.cfg.framegenVectors ? 2 : 0; }

bool live_remakes(const DlssLive& l) {
    const int views = live_views(l);
    const int scale = !l.on && views > 0 ? 100 : (std::max)(33, (std::min)(100, l.focusScale));
    return views != d.cfg.views || scale != d.cfg.focusScale || l.preset != d.cfg.preset || l.eyePreset != d.cfg.eyePreset ||
           l.upscaler != d.cfg.upscaler || l.fsrProvider != d.cfg.fsrProvider;
}

// Texture sharpening and the lights' glow: no feature to make again, from the next pass.
void apply_live_sharpening(const DlssLive& l) {
    const int glow = l.lightGlow == kLightGlowBrightLights ? l.lightGlow : (std::max)(0, (std::min)(100, l.lightGlow));
    if (glow != d.cfg.lightGlow) {
        const bool wasBright = d.cfg.lightGlow == kLightGlowBrightLights;
        d.cfg.lightGlow = glow;
        if (glow == kLightGlowBrightLights) {
            say("live: the lights' glow Bright lights (the drawn view's peaks merged over the upscaler's output, DLSS's "
                "exposure its own)");
        } else {
            say("live: the lights' glow %d%% (DLSS's exposure x%.4f)", glow,
                dlss_light_glow_scale(glow, d.cfg.glowScaleLow, d.cfg.glowScaleHigh));
        }
        if (wasBright) {  // its textures go with it (between frames)
            int held = 0;
            for (Slot& s : d.slots) {
                held += s.hlMerged ? 1 : 0;
                release_highlights(s);
            }
            say("live: Bright lights' textures of %d views let go of", held);
        }
    }
    if (l.textureSharpening == d.cfg.textureSharpening)
        return;
    d.cfg.textureSharpening = l.textureSharpening;
    say("live: texture sharpening %s", l.textureSharpening >= 2   ? "on the focus views and the eyes"
                                       : l.textureSharpening == 1 ? "on the focus views"
                                                                  : "off");
}

// The player's change, between frames on the render thread (dlss_frame_end). `changes`: the dlss_live calls it gathers.
void apply_live(const DlssLive& l, unsigned changes) {
    const int views = live_views(l);
    const bool vectorsOnly = !l.on && views > 0;
    const int scale = vectorsOnly ? 100 : (std::max)(33, (std::min)(100, l.focusScale));
    const bool was = d.cfg.views > 0 && !d.off;
    apply_live_sharpening(l);
    if (!live_remakes(l))
        return;
    const bool otherUpscaler = l.upscaler != d.cfg.upscaler;
    // Another FSR version ([dlss] fsr_version): FSR's contexts made again with it at their next pass (DLSS's untouched).
    const bool otherFsr = l.fsrProvider != d.cfg.fsrProvider;
    if (otherFsr) {
        d.cfg.fsrProvider = l.fsrProvider;
        const fsr::Provider provider = l.fsrProvider == 3 ? fsr::Provider::Fsr3 : fsr::Provider::Newest;
        fsr::set_provider(provider);
        d.fsrProviderNamed = false;  // the next context names the one it took
        int released = 0;
        for (Slot& s : d.slots)
            if (s.fsrView) {
                release_slot(s);
                ++released;
            }
        say("live: the FSR version %s (%d FSR contexts made again at their next pass)",
            provider == fsr::Provider::Fsr3 ? "FSR 3.1 (the newest FSR 3.x)" : "the newest AMD offers (FSR 4 where the GPU has it)",
            released);
    }
    if ((!views && d.cfg.views) || otherUpscaler || vectorsOnly != d.vectorsOnly) {  // off (NGX and FSR stay started until the session ends), or
        for (Slot& s : d.slots)                       // the other upscaler's to make
            release_slot(s);
    }
    {
        std::lock_guard guard(d.mutex);  // the jitter reads these on xrLocateViews' thread
        if ((views && !was) || otherUpscaler)
            d.off = false;  // on again: a session's earlier refusal (NGX, the features) is tried once more
        d.cfg.upscaler = l.upscaler;
        d.cfg.views = views;
        d.vectorsOnly = vectorsOnly;
        d.cfg.jitter = vectorsOnly ? false : d.jitterAsked;
        d.cfg.focusScale = scale;
        d.cfg.preset = l.preset;
        d.cfg.eyePreset = l.eyePreset;
        d.phases = views >= 2 ? dlss::jitter_phases(scale / 100.0) : dlss::kJitterPhases;
        d.focusSrOff = false;  // a new mode is tried afresh
        if (!views || vectorsOnly) {
            d.lastFrameOk = false;
            d.focusOk[0] = d.focusOk[1] = false;
            d.eye[0] = d.eye[1] = d.focus[0] = d.focus[1] = Jitter{};
        }
        d.evaluated[0] = d.evaluated[1] = d.focusEvaluated[0] = d.focusEvaluated[1] = false;
    }
    d.createFailures = 0;
    if (otherUpscaler)
        say("live: the upscaler is now %s%s", backend_name(wanted_backend()),
            wanted_backend() != l.upscaler ? " (the GPU is AMD's)" : "");
    if (vectorsOnly)
        say("live: off (the features released; the eyes' vectors kept for frame generation; %u change%s)", changes,
            changes == 1 ? "" : "s");
    else if (!views)
        say("live: off (the features released; %u change%s)", changes, changes == 1 ? "" : "s");
    else
        say("live: %s on the eyes (preset %s), the focus views %s (%d%%, preset %s), %u jitter phases (%u change%s "
            "gathered, %lld ms settled)",
            was ? "DLAA" : "on: DLAA", dlss::preset_name(l.eyePreset >= 0 ? l.eyePreset : l.preset),
            dlss::focus_mode_name(scale), scale, dlss::preset_name(l.preset), d.phases, changes,
            changes == 1 ? "" : "s", static_cast<long long>(kLiveSettle.count()));
}

}  // namespace

void dlss_live_settle_for_tests(int ms) { kLiveSettle = std::chrono::milliseconds(ms < 0 ? 0 : ms); }
unsigned long long dlss_evaluations_total() { return d.evaluationsTotal; }
unsigned long long dlss_light_glow_views_total() { return d.glowViewsTotal; }

unsigned dlss_glow_study_label(std::wstring& title, std::wstring& line) {
    std::lock_guard guard(gtLabelMutex);
    title = gtLabelTitle;
    line = gtLabelLine;
    return gtLabelSeq;
}

double dlss_glow_scene_brightness() { return d.gtMeterHave ? std::exp2(d.gtLogMean) : 0; }
unsigned long long dlss_bright_lights_views_total() { return d.brightViewsTotal; }
int dlss_bright_lights_views_held() {
    int held = 0;
    for (const Slot& s : d.slots)
        held += s.hlMerged || s.hlDrawn || s.hlOutputSrv ? 1 : 0;
    return held;
}

double dlss_light_glow_scale(int percent, double low, double high) {
    if (percent <= 0 || percent > 100 || !(low > 0) || !(high > 0))  // off, or Bright lights (DLSS's own exposure)
        return 1;
    // Log-linear: 0 -> 1, 50 -> low, 100 -> high.
    const double t = (std::min)(100, percent) / 50.0;
    return t <= 1 ? std::pow(low, t) : low * std::pow(high / low, t - 1);
}
int dlss_upscaler_in_use() { return d.backend; }

const wchar_t* dlss_upscaler_badge() {
    switch (badge.load()) {
    case 0: return L"DLSS";
    case 400: case 401: case 402: case 403: case 404: case 405: return L"FSR4";
    case 301: return L"FSR3.1";
    case 300: return L"FSR3";
    default: return badge.load() >= 400 ? L"FSR4" : badge.load() >= 300 ? L"FSR3" : L"FSR";
    }
}
unsigned long long dlss_stretched_total() { return d.stretchedTotal; }

void dlss_stretch_focus(ID3D11DeviceContext* context, ID3D11Resource* resolved, unsigned x, unsigned w, unsigned h,
                        unsigned ow, unsigned oh) {
    if (context && (w < ow || h < oh))
        stretch_focus(context, resolved, x, w, h, ow, oh);
}

bool dlss_vectors_only() { return d.vectorsOnly && dlss_wanted(); }

bool dlss_framegen_vectors(int eye, FramegenVectors& out) {
    out = {};
    if (eye < 0 || eye > 3 || !d.cfg.framegenVectors || !dlss_wanted())
        return false;
    const Slot& s = d.slots[eye];
    if (!s.fgVectorsSrv || !s.depthSrv || !s.fgFrame)
        return false;
    out.motion = s.fgVectorsSrv.Get();
    out.depth = s.depthSrv.Get();
    out.width = s.plain ? s.texW : s.width;
    out.height = s.plain ? s.texH : s.height;
    out.viewWidth = s.width;
    out.viewHeight = s.height;
    out.depthTerms[0] = s.fgDepthTerms[0];
    out.depthTerms[1] = s.fgDepthTerms[1];
    out.fresh = s.fgFrame + 1 == d.frame;  // made in the frame dlss_frame_end last ended
    out.headRemoved = s.fgHead;
    out.jitter[0] = s.fgJitter[0];
    out.jitter[1] = s.fgJitter[1];
    return true;
}

void dlss_frame_end(unsigned long long frame) {
    flow::frame_end(frame);  // the optical flow's line every 900 frames
    DlssLive live;
    bool pending, settled = true;
    unsigned changes = 0;
    {
        std::lock_guard guard(d.mutex);
        pending = d.livePending;
        live = d.live;
        if (pending && live_remakes(live) && std::chrono::steady_clock::now() - d.liveAt < kLiveSettle)
            settled = false;  // kept pending: the features once the player stops changing them
        if (pending && settled) {
            d.livePending = false;
            changes = d.liveChanges;
            d.liveChanges = 0;
        }
    }
    if (pending && settled)
        apply_live(live, changes);
    else if (pending)
        apply_live_sharpening(live);
    nr_frame_end(frame);
    if (d.ready && (d.copy.taken[0].pending || d.copy.taken[1].pending)) {
        ComPtr<ID3D11DeviceContext> context;
        d.device->GetImmediateContext(&context);
        read_depth_measure(context.Get());
    }
    {  // FSR's frame time (its own clock between frame ends), and its released contexts collected
        const auto now = std::chrono::steady_clock::now();
        if (d.lastFrameEnd.time_since_epoch().count())
            d.frameMs = std::clamp(std::chrono::duration<double, std::milli>(now - d.lastFrameEnd).count(), 1.0, 100.0);
        d.lastFrameEnd = now;
        fsr::collect();
    }
    if (!d.cfg.views)
        return;
    {
        // Jitter next frame only where DLSS processed the view this frame: the eyes (one FOV shift for both) if it
        // processed both, each focus view if it processed that one.
        std::lock_guard guard(d.mutex);
        d.lastFrameOk = d.evaluated[0] && d.evaluated[1] && !d.off;
        for (int e = 0; e < 2; ++e)
            d.focusOk[e] = d.focusEvaluated[e] && !d.off;
        // Logged once a stretch of frames in which a view was tried and failed (not a frame without passes: menus,
        // loading), a few stretches a session.
        const bool failedNow = d.failures != d.failuresAtFrameEnd;
        const bool settlingNow = d.resizeWaits != d.resizeWaitsAtFrameEnd;  // a new size waiting (kResizeSettleMs)
        if (failedNow && !d.jitterHeld && d.cfg.jitter && !d.off && d.jitterHeldLogged < 3) {
            ++d.jitterHeldLogged;
            say("frame %llu: a view wasn't processed (eyes %d %d, focus views %d %d): no jitter on it until it is", d.frame,
                d.evaluated[0] ? 1 : 0, d.evaluated[1] ? 1 : 0, d.focusEvaluated[0] ? 1 : 0, d.focusEvaluated[1] ? 1 : 0);
        }
        d.jitterHeld = failedNow || settlingNow || (d.jitterHeld && !(d.lastFrameOk && d.focusOk[0] && d.focusOk[1]));
        d.evaluated[0] = d.evaluated[1] = d.focusEvaluated[0] = d.focusEvaluated[1] = false;
    }
    if (d.ready && d.gtShadersOk) {  // the glow trail's study: its window's sums
        ComPtr<ID3D11DeviceContext> context;
        d.device->GetImmediateContext(&context);
        glow_study_frame_end(context.Get());
    }
    ++d.frame;
    if (frame - d.statsFrame >= 900) {
        d.statsFrame = frame;
        if (d.evaluations || d.failures || d.stretched) {
            char focusSizes[2][48];
            for (int i = 0; i < 2; ++i) {
                const Slot& s = d.slots[2 + i];
                if (s.outWidth != s.width || s.outHeight != s.height)
                    std::snprintf(focusSizes[i], sizeof(focusSizes[i]), "%ux%u up to %ux%u", s.width, s.height, s.outWidth,
                                  s.outHeight);
                else
                    std::snprintf(focusSizes[i], sizeof(focusSizes[i]), "%ux%u", s.width, s.height);
            }
            say("%llu evaluations, %llu failed, %llu features made again (%llu views left as drawn while a new size "
                "settled), %llu frames with jitter, %llu focus views "
                "stretched, %llu views with moving objects' motion since the last line; views %ux%u %ux%u, focus %s %s; "
                "jitter sign %s",
                d.evaluations, d.failures, d.recreated, d.resizeWaits, d.jitteredFrames, d.stretched, d.objectViews, d.slots[0].width,
                d.slots[0].height,
                d.slots[1].width, d.slots[1].height, focusSizes[0], focusSizes[1],
                d.jitterDead ? "none (it doesn't reach the projection)" : !d.signDecided ? "not settled yet"
                : d.sign[0] > 0 && d.sign[1] > 0 ? "as asked" : "negated on an axis");
            if (d.cfg.lightGlow == kLightGlowBrightLights || d.brightViews)
                say("the lights' glow Bright lights: %llu views merged with their drawn peaks since the last line (%s)",
                    d.brightViews, backend_name(d.backend));
            else if (d.cfg.lightGlow > 0 || d.glowViews)
                say("the lights' glow %d%%: %llu views at DLSS's exposure x%.4f since the last line", d.cfg.lightGlow,
                    d.glowViews, dlss_light_glow_scale(d.cfg.lightGlow, d.cfg.glowScaleLow, d.cfg.glowScaleHigh));
            d.glowViews = 0;
            d.brightViews = 0;
            if (d.bands || d.bandFallbacks || d.composed)
                say("focus views over a band of their rows: %llu (%.0f%% of their rows each); %llu whose rest took the eye's "
                    "image after DLSS (%llu drawn into the scene itself), %llu that kept the pass's own (the band or the eye "
                    "not evaluated); band features %ux%u %ux%u since the last line",
                    d.bands, d.bands ? 100.0 * d.bandShare / d.bands : 0.0, d.composed, d.bandDirect, d.bandFallbacks,
                    d.slots[4].width, d.slots[4].height, d.slots[5].width, d.slots[5].height);
            d.bands = d.bandFallbacks = d.composed = d.bandDirect = 0;
            d.bandShare = 0;
            if (d.copy.used || d.copy.measured)
                say("depth before the transparents: %llu passes read it, %llu only measured it (the A/B's other side) "
                    "since the last line",
                    d.copy.used, d.copy.measured);
            d.copy.used = d.copy.measured = 0;
            if (d.markViews)
                say("screen marks: %llu views' vectors pointed far off the view at the pixels marked changed since the "
                    "last line",
                    d.markViews);
            d.markViews = 0;
            if (d.backend == 1) {  // FSR's own GPU time per view (its D3D12 queue's timestamps)
                double ms[4];
                for (int i = 0; i < 4; ++i)
                    ms[i] = fsr::take_gpu_ms(d.slots[i].fsrView);
                say("FSR GPU per evaluation: eyes %.2f %.2f ms, focus views %.2f %.2f ms (%s); frame %.1f ms", ms[0], ms[1], ms[2],
                    ms[3], fsr::provider_in_use().c_str(), d.frameMs);
            }
        }
        if (d.vectorsOnly && (d.plainPasses || d.plainMade))
            say("vectors only (frame generation, DLSS off): %llu eye passes (%llu with the other cars' motion), %llu slots "
                "made since the last line (one per eye at a new size)",
                d.plainPasses, d.objectViews, d.plainMade);
        d.plainPasses = d.plainMade = 0;
        d.evaluations = d.failures = d.recreated = d.jitteredFrames = d.stretched = d.objectViews = d.resizeWaits = 0;
    }
    d.failuresAtFrameEnd = d.failures;
    d.resizeWaitsAtFrameEnd = d.resizeWaits;
}

}  // namespace simqvfr
