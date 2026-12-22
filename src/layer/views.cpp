// Locating views: the focus views' FOV, the submitted FOV's log, and the LocateViews hook.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "dev_build.h"
#include "engine/d3d12_multiview.h"
#include "engine/vectors_service.h"
#include "games/ac/crop_live.h"
#include "log.h"
#include "quad/focus_converge.h"
#include "quad/focus_offset.h"
#include "quad/focus_turn.h"
#include "quad/fov_crop.h"
#include "xr.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

// Narrows [lo, hi] (angles) to `fraction` of its tangent-space width, centred straight ahead and shifted inwards
// where the view ends (focus_only).
void narrow(float& loAngle, float& hiAngle, double fraction) {
    const double lo = std::tan(loAngle), hi = std::tan(hiAngle);
    const double half = (hi - lo) * fraction / 2;
    const double centre = std::clamp(0.0, lo + half, hi - half);
    loAngle = static_cast<float>(std::atan(centre - half));
    hiAngle = static_cast<float>(std::atan(centre + half));
}

// The convergence now and then in the log: the distance, where from, and the boxes' horizontal tangents.
void convergence_note(double distance, bool fromGame, const float (&tan)[2][2]) {
    static std::uint64_t calls = 0;
    static double minD = 1e9, maxD = 0;
    minD = std::min(minD, distance);
    maxD = std::max(maxD, distance);
    if (++calls % 1800 != 1)
        return;
    logf("views4 converge: the focus boxes on a point %.2f m away (%s; %.2f-%.2f m since the last note), boxes at "
         "x tangent %.4f (left eye) and %.4f (right eye)",
         distance, fromGame ? "the game's depth at the gaze" : "[quad] converge_m", minD, maxD, tan[0][0], tan[1][0]);
    minD = 1e9;
    maxD = 0;
}

// A lost gaze glides back ([quad] gaze_recentre_ms): from the last gaze the box followed to the head's forward axis,
// then the fixed box. Render thread.
struct Recentre {
    bool have = false, gliding = false;
    XrVector3f last{0, 0, -1};
    std::chrono::steady_clock::time_point start{};
} recentre;

// The gaze for this xrLocateViews: the eye gaze extension's (gaze_now), else with `runtimeToo` the runtime's (a quad view
// session with foveated rendering), then held by the dead-zone (steady_gaze); lost, it glides back to straight ahead
// (Recentre) before the fixed box takes over. `trace` (gaze_trace on): what was picked.
bool pick_gaze(XrSession session, const XrViewLocateInfo* info, const XrView* views, bool runtimeToo,
               XrVector3f& direction, GazeTraceFrame* trace) {
    const bool ext = experiment.gaze && gaze_now(session, info->space, info->displayTime, direction);
    const bool fromRuntime = !ext && runtimeToo && experiment.gaze && runtime_gaze(info->space, info->displayTime, direction);
    const bool gazing = ext || fromRuntime;
    const uint64_t moves = gazeHold.moves.load(std::memory_order_relaxed);
    if (trace) {
        trace->source = ext ? 'E' : fromRuntime ? 'N' : 'C';
        trace->raw = direction;
    }
    const XrQuaternionf eyeOriNow[2] = {views[0].pose.orientation, views[1].pose.orientation};
    const double zone = steady_gaze(gazing, direction, eyes_middle(eyeOriNow));
    bool gliding = false;
    if (gazing) {  // look to show (layer/overlay.cpp): the held gaze in head space, for the head-locked cards
        const XrVector3f inHead = rotate(qconj(eyes_middle(eyeOriNow)), direction);
        osd.lookGazeX.store(inHead.x, std::memory_order_relaxed);
        osd.lookGazeY.store(inHead.y, std::memory_order_relaxed);
        osd.lookGazeZ.store(inHead.z, std::memory_order_relaxed);
        osd.lookGazeQpc.store(qpc_now(), std::memory_order_release);
    }
    if (gazing) {
        recentre.have = true;
        recentre.gliding = false;
        recentre.last = direction;
    } else if (experiment.gaze && recentre.have && experiment.gazeRecentreMs > 0) {
        const auto now = std::chrono::steady_clock::now();
        if (!recentre.gliding) {
            recentre.gliding = true;
            recentre.start = now;
        }
        const double t =
            std::chrono::duration<double, std::milli>(now - recentre.start).count() / experiment.gazeRecentreMs;
        if (t < 1) {
            const XrQuaternionf eyeOri[2] = {views[0].pose.orientation, views[1].pose.orientation};
            const XrVector3f ahead = rotate(eyes_middle(eyeOri), {0, 0, -1});
            const float w = static_cast<float>(t * t * (3 - 2 * t));  // smoothstep
            const XrVector3f& a = recentre.last;
            XrVector3f d{a.x + (ahead.x - a.x) * w, a.y + (ahead.y - a.y) * w, a.z + (ahead.z - a.z) * w};
            const float n = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            if (n > 1e-4f) {
                direction = {d.x / n, d.y / n, d.z / n};
                gliding = true;
            }
        } else {
            recentre.have = recentre.gliding = false;
        }
    }
    if (trace) {
        trace->held = direction;
        trace->holdMoved = gazeHold.moves.load(std::memory_order_relaxed) != moves;
        trace->zoneDeg = zone;
        trace->gazing = gazing || gliding;
        if (gliding)
            trace->source = 'G';
    }
    return gazing || gliding;
}

// The gaze trace's frame record started: where and when this call locates, and the head (the eyes' middle).
void trace_begin(GazeTraceFrame& trace, int site, const XrViewLocateInfo* info, const XrView* views) {
    trace.site = site;
    trace.space = info->space;
    trace.time = info->displayTime;
    const XrQuaternionf eyeOri[2] = {views[0].pose.orientation, views[1].pose.orientation};
    trace.head = eyes_middle(eyeOri);
}

void trace_end(GazeTraceFrame& trace, const float (&tan)[2][2], const bool (&valid)[2], double distance, bool fromGame) {
    std::memcpy(trace.tan, tan, sizeof(tan));
    trace.valid[0] = valid[0];
    trace.valid[1] = valid[1];
    trace.distance = distance;
    trace.fromGame = fromGame;
    gaze_trace_frame(trace);
}

// Each eye's box centre as tangents in that eye's frame (x right, y up). The gaze ray turned into each eye, or with the
// gaze off nothing (`valid` false: the caller's default). `distance` > 0: both boxes on the point that far along the gaze
// (or the head's forward axis), as each eye sees it (focus_converge.h), so they cover the same thing in both eyes.
void aim_boxes(const XrView* views, bool gazing, const XrVector3f& direction, double distance, float (&tan)[2][2],
               bool (&valid)[2]) {
    for (int e = 0; e < 2; ++e) {
        valid[e] = false;
        if (!gazing)
            continue;
        const XrVector3f d = rotate(qconj(views[e].pose.orientation), direction);
        valid[e] = d.z < -0.1f;
        if (valid[e]) {
            tan[e][0] = d.x / -d.z;
            tan[e][1] = d.y / -d.z;
        }
    }
    if (distance > 0) {
        const XrVector3f eyePos[2] = {views[0].pose.position, views[1].pose.position};
        const XrQuaternionf eyeOri[2] = {views[0].pose.orientation, views[1].pose.orientation};
        const XrVector3f aim = gazing ? direction : rotate_by(eyes_middle(eyeOri), XrVector3f{0, 0, -1});
        converged_tangents(eyePos, eyeOri, eyes_middle(eyePos), aim, distance, tan, valid);
    }
}

// The game's depth read for the fixation distance aimed along the gaze with no convergence (the left eye's tangents of
// the gaze, or of the head's forward axis, the box's offset applied): independent of the distance, so the read can't
// chase its own result (GameAdapter::qvfr_set_fixation_aim).
void aim_fixation(const XrView* views, bool gazing, const XrVector3f& direction, int offsetX, int offsetY) {
    const XrQuaternionf eyeOri[2] = {views[0].pose.orientation, views[1].pose.orientation};
    const XrVector3f aim = gazing ? direction : rotate_by(eyes_middle(eyeOri), XrVector3f{0, 0, -1});
    const XrVector3f d = rotate(qconj(views[0].pose.orientation), aim);
    float tan[2] = {0, 0};
    const bool valid = d.z < -0.1f;
    if (valid) {
        tan[0] = d.x / -d.z;
        tan[1] = d.y / -d.z;
        offset_tan(tan, offsetX, offsetY);
    }
    game->qvfr_set_fixation_aim(tan, valid);
}

// How far to converge the boxes: the game's fixation distance (its depth where the eyes look; [experiment]
// views4_converge=0 turns it off), else [quad] converge_m; 0: parallel. `fromGame`: the game's.
double converge_distance(bool& fromGame) {
    const double fixation = experiment.views4Converge ? game->qvfr_fixation_m() : 0.0;
    fromGame = fixation > 0;
    return fromGame ? fixation : experiment.convergeM;
}

// Development builds: the self-test's fixed head ([experiment] dev_pose, dev_pose_yaw, dev_pose_pitch, live). An unworn
// headset points anywhere (at the roof on its stand); the eyes keep their offsets and turns against the head, the head
// is held at the first position seen and faces yaw/pitch (degrees) in the game's space.
std::atomic<bool> devPoseOn{false};
std::atomic<float> devPoseYaw{0}, devPosePitch{0};
bool devPoseHeld = false;
XrVector3f devPoseCentre{};

void dev_pose_apply(XrView* views) {
    if (!kDevBuild || !devPoseOn.load(std::memory_order_relaxed)) {
        devPoseHeld = false;
        return;
    }
    XrQuaternionf a = views[0].pose.orientation, b = views[1].pose.orientation;
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0)
        b = {-b.x, -b.y, -b.z, -b.w};
    XrQuaternionf head{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
    const float n = std::sqrt(head.x * head.x + head.y * head.y + head.z * head.z + head.w * head.w);
    if (n < 1e-6f)
        return;
    head = {head.x / n, head.y / n, head.z / n, head.w / n};
    const XrVector3f& p0 = views[0].pose.position;
    const XrVector3f& p1 = views[1].pose.position;
    const XrVector3f centre{(p0.x + p1.x) / 2, (p0.y + p1.y) / 2, (p0.z + p1.z) / 2};
    if (!devPoseHeld) {
        devPoseHeld = true;
        devPoseCentre = centre;
        logf("dev pose: the head held at %.3f,%.3f,%.3f facing yaw %.1f pitch %.1f deg (self-test)", centre.x, centre.y,
             centre.z, devPoseYaw.load(), devPosePitch.load());
    }
    constexpr float kRad = 3.14159265f / 180.0f;
    const float yaw = devPoseYaw.load(std::memory_order_relaxed) * kRad * 0.5f;
    const float pitch = devPosePitch.load(std::memory_order_relaxed) * kRad * 0.5f;
    const XrQuaternionf qYaw{0, std::sin(yaw), 0, std::cos(yaw)}, qPitch{std::sin(pitch), 0, 0, std::cos(pitch)};
    const XrQuaternionf fixed = qmul(qYaw, qPitch);
    for (int e = 0; e < 2; ++e) {
        const XrVector3f& p = views[e].pose.position;
        const XrVector3f local = rotate(qconj(head), {p.x - centre.x, p.y - centre.y, p.z - centre.z});
        const XrVector3f turned = rotate(fixed, local);
        views[e].pose.position = {devPoseCentre.x + turned.x, devPoseCentre.y + turned.y, devPoseCentre.z + turned.z};
        views[e].pose.orientation = qmul(fixed, qmul(qconj(head), views[e].pose.orientation));
    }
}

XrResult locate_views(XrSession session, const XrViewLocateInfo* info, XrViewState* state, uint32_t capacity,
                      uint32_t* countOutput, XrView* views) {
    XrResult r = next.LocateViews(session, info, state, capacity, countOutput, views);
    if (kDevBuild && XR_SUCCEEDED(r) && views && countOutput && std::min(*countOutput, capacity) >= 2 &&
        info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO)
        dev_pose_apply(views);
    // The FOV crop: ACE renders, and submits, the cropped FOV (everything below follows it).
    const FovCrop crop = experiment.crop();
    const bool stereo = XR_SUCCEEDED(r) && views && countOutput && std::min(*countOutput, capacity) >= 2 &&
                        info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    // Save the original angles before exposing the cropped projection to the renderer.
    XrFovf runtimeFov[2];
    if (stereo)
        for (int i = 0; i < 2; ++i) {
            runtimeFov[i] = views[i].fov;
            views[i].fov = crop_fov(views[i].fov, crop, i);
        }
    if (!experiment.views4 && stereo && game->wants_gaze() &&
        !(experiment.gaze && gaze_skips_space(info->space, info->displayTime))) {
        // The gaze as tangents in each eye's frame, converged as for views4 below.
        game->qvfr_note_views(views, std::min(*countOutput, capacity));
        float tan[2][2] = {};
        bool valid[2] = {};
        XrVector3f direction{0, 0, -1};
        GazeTraceFrame trace;
        GazeTraceFrame* const tracing = gaze_trace_on() ? &trace : nullptr;
        if (tracing)
            trace_begin(trace, 1, info, views);
        const bool gazing = pick_gaze(session, info, views, false, direction, tracing);
        aim_fixation(views, gazing, direction, gazing ? experiment.gazeOffsetX : experiment.fixedOffsetX,
                     gazing ? experiment.gazeOffsetY : experiment.fixedOffsetY);
        bool fromGame = false;
        const double distance = converge_distance(fromGame);
        aim_boxes(views, gazing, direction, distance, tan, valid);
        if (distance > 0)
            convergence_note(distance, fromGame, tan);
        // The menu's offset: on the gaze when tracked, on straight ahead otherwise (focus_offset.h).
        for (int e = 0; e < 2; ++e) {
            const bool tracked = gazing && valid[e];
            if (!valid[e])
                tan[e][0] = tan[e][1] = 0;
            tan[e][0] = static_cast<float>(
                offset_tan_x(tan[e][0], tracked ? experiment.gazeOffsetX : experiment.fixedOffsetX));
            tan[e][1] = static_cast<float>(
                offset_tan_y(tan[e][1], tracked ? experiment.gazeOffsetY : experiment.fixedOffsetY));
            valid[e] = true;
        }
        if (tracing)
            trace_end(trace, tan, valid, distance, fromGame);
        game->qvfr_set_gaze(tan, valid, gazing);
    }
    // RF2 (QVFR in its adapter, no views4) needs the real stereo OpenXR FOV too; every other game as before.
    if ((experiment.views4 && XR_SUCCEEDED(r) && views && countOutput) || (stereo && game->adapter_qvfr()))
        game->qvfr_note_views(views, std::min(*countOutput, capacity));

    if (experiment.views4 && XR_SUCCEEDED(r) && views && countOutput) {
        if (views4_outline_on() && *countOutput >= 2 && capacity >= 2) {
            std::lock_guard guard(v4outline.mutex);
            v4outline.fov[0] = views[0].fov;
            v4outline.fov[1] = views[1].fov;
            v4outline.fovValid = true;
        }
        if (experiment.composing() && *countOutput >= 2 && capacity >= 2) {
            {
                std::lock_guard guard(quad.mutex);
                quad.v4Fov[0] = views[0].fov;
                quad.v4Fov[1] = views[1].fov;
                if (stereo) {
                    quad.v4Crop = crop;
                    quad.v4RuntimeFov[0] = runtimeFov[0];
                    quad.v4RuntimeFov[1] = runtimeFov[1];
                    // Each eye against the head (the eyes' middle orientation): canted displays turn the eyes.
                    XrQuaternionf a = views[0].pose.orientation, b = views[1].pose.orientation;
                    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0)
                        b = {-b.x, -b.y, -b.z, -b.w};
                    XrQuaternionf head{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
                    const float n = std::sqrt(head.x * head.x + head.y * head.y + head.z * head.z + head.w * head.w);
                    if (n > 1e-6f) {
                        head = {head.x / n, head.y / n, head.z / n, head.w / n};
                        quad.v4EyeTurn[0] = qmul(qconj(head), views[0].pose.orientation);
                        quad.v4EyeTurn[1] = qmul(qconj(head), views[1].pose.orientation);
                        // Each eye from the eyes' middle (the helmet's depth): half the IPD, in the head's frame.
                        const XrVector3f& p0 = views[0].pose.position;
                        const XrVector3f& p1 = views[1].pose.position;
                        const XrVector3f half{(p0.x - p1.x) / 2, (p0.y - p1.y) / 2, (p0.z - p1.z) / 2};
                        quad.v4EyeOffset[0] = rotate(qconj(head), half);
                        quad.v4EyeOffset[1] = {-quad.v4EyeOffset[0].x, -quad.v4EyeOffset[0].y, -quad.v4EyeOffset[0].z};
                    }
                }
                quad.v4FovValid = true;
            }
            // Gaze: where the gaze ray points in each eye's frame (canted displays rotate each eye), as
            // tangents; the focus cameras turn towards it, clamped against the FOV ACE renders with
            // (fill_focus_cameras). Untracked gaze recentres after kGazeHoldNs. The offset
            // (focus_offset.h) moves the tracked gaze, or the fixed box off each eye's forward axis.
            // A head-locked call (OpenComposite's eyes-to-head query) leaves the gaze to the scene-space one
            // (gaze_skips_space).
            // A quad view session: each eye's box centred in the runtime's focus view just located (its own eye
            // tracking with the gaze on, where it keeps them with it off), so the box sits inside what the runtime
            // shows of views 2-3; the gaze dead-zone, convergence and offset don't apply (the runtime places them).
            float regions[2][4];
            bool exactRegion = false;
            const bool haveRegion = runtime_focus_regions(info->displayTime, regions, &exactRegion);
            const bool inRuntimeFocus = haveRegion && exactRegion;
            GazeTraceFrame trace;
            GazeTraceFrame* const tracing =
                gaze_trace_on() && !(experiment.gaze && gaze_skips_space(info->space, info->displayTime)) ? &trace
                                                                                                           : nullptr;
            if (tracing) {
                trace_begin(trace, 0, info, views);
                trace.regionHave = haveRegion;
                trace.regionExact = exactRegion;
                if (haveRegion)
                    for (int e = 0; e < 2; ++e) {
                        trace.regionTan[e][0] = 0.5f * (regions[e][0] + regions[e][1]);
                        trace.regionTan[e][1] = 0.5f * (regions[e][2] + regions[e][3]);
                    }
                XrVector3f runtimeDir{0, 0, -1};
                trace.runtimeOk = runtime_gaze(info->space, info->displayTime, runtimeDir);
                trace.runtimeDir = runtimeDir;
            }
            if (inRuntimeFocus) {
                float tan[2][2];
                const bool valid[2] = {true, true};
                for (int e = 0; e < 2; ++e) {
                    tan[e][0] = 0.5f * (regions[e][0] + regions[e][1]);
                    tan[e][1] = 0.5f * (regions[e][2] + regions[e][3]);
                }
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    logf("native quad views: the focus boxes centred in the runtime's focus views (left eye at "
                         "tangents %.3f, %.3f; %s); the gaze dead-zone, convergence and offset don't apply",
                         tan[0][0], tan[0][1],
                         experiment.gaze ? "its eye tracking" : "the gaze off: where it keeps them unfoveated");
                }
                if (tracing) {
                    // The eye gaze extension looked up too (only for the trace: nothing on screen uses it here), to
                    // compare the runtime's focus views with it.
                    XrVector3f ext{0, 0, -1};
                    trace.gazing = experiment.gaze && gaze_now(session, info->space, info->displayTime, ext);
                    trace.raw = trace.held = ext;
                    trace.source = 'R';
                    trace_end(trace, tan, valid, 0, false);
                }
                game->qvfr_set_gaze(tan, valid, experiment.gaze);
            }
            if (!inRuntimeFocus && !(experiment.gaze && gaze_skips_space(info->space, info->displayTime))) {
                float tan[2][2] = {};
                bool valid[2] = {};
                XrVector3f direction{0, 0, -1};
                // The eye gaze extension's gaze, else (a quad view session with foveated rendering) the runtime's.
                const bool gazing = pick_gaze(session, info, views, true, direction, tracing);
                const int offset = gazing ? experiment.gazeOffsetY : experiment.fixedOffsetY;
                const int offsetX = gazing ? experiment.gazeOffsetX : experiment.fixedOffsetX;
                // Converging (focus_converge.h): both boxes on the point the eyes look at, the gaze (or the head's
                // forward axis) out to the fixation distance, each as its eye sees it. Without a distance, parallel.
                aim_fixation(views, gazing, direction, offsetX, offset);
                bool fromGame = false;
                const double distance = converge_distance(fromGame);
                aim_boxes(views, gazing, direction, distance, tan, valid);
                if (distance > 0)
                    convergence_note(distance, fromGame, tan);
                for (int e = 0; e < 2; ++e)
                    if (!gazing && !valid[e] && (offset != 0 || offsetX != 0)) {  // the fixed box, moved off ahead
                        tan[e][0] = tan[e][1] = 0;
                        valid[e] = true;
                    }
                for (int e = 0; e < 2; ++e)
                    if (valid[e])
                        offset_tan(tan[e], offsetX, offset);
                if (tracing)
                    trace_end(trace, tan, valid, distance, fromGame);
                // A crop asked tighter than the one the game renders with (live_ini.cpp crop_shown_apply: Assetto
                // Corsa): the boxes kept inside the crop shown now, the convergence kept (games/ac/crop_live.h). An
                // untracked eye's box (straight ahead) is placed too, so it is kept as well. Never for a game
                // whose crop isn't held (live_ini.cpp crop_held).
                if (experiment.cropMasked && stereo) {
                    float located[2][4];
                    for (int e = 0; e < 2; ++e) {
                        fov_tangents(views[e].fov, located[e]);
                        if (!valid[e]) {
                            tan[e][0] = tan[e][1] = 0;
                            valid[e] = true;
                        }
                    }
                    ac::keep_boxes_in_shown(located, crop, experiment.crop_shown(), experiment.box_x(), experiment.box_y(),
                                            tan);
                }
                game->qvfr_set_gaze(tan, valid, gazing);
            }
        }
    }
    if (experiment.replayCompose && stereo) {  // the API path: the FOV ACE renders each eye with, the crop, the gaze
        {
            std::lock_guard guard(quad.mutex);
            quad.v4Fov[0] = views[0].fov;
            quad.v4Fov[1] = views[1].fov;
            quad.v4Crop = crop;
            // Each eye against the head (the eyes' middle orientation) and from the eyes' middle: the helmet's frame.
            XrQuaternionf a = views[0].pose.orientation, b = views[1].pose.orientation;
            if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0)
                b = {-b.x, -b.y, -b.z, -b.w};
            XrQuaternionf head{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
            const float n = std::sqrt(head.x * head.x + head.y * head.y + head.z * head.z + head.w * head.w);
            if (n > 1e-6f) {
                head = {head.x / n, head.y / n, head.z / n, head.w / n};
                quad.v4EyeTurn[0] = qmul(qconj(head), views[0].pose.orientation);
                quad.v4EyeTurn[1] = qmul(qconj(head), views[1].pose.orientation);
                const XrVector3f& p0 = views[0].pose.position;
                const XrVector3f& p1 = views[1].pose.position;
                const XrVector3f half{(p0.x - p1.x) / 2, (p0.y - p1.y) / 2, (p0.z - p1.z) / 2};
                quad.v4EyeOffset[0] = rotate(qconj(head), half);
                quad.v4EyeOffset[1] = {-quad.v4EyeOffset[0].x, -quad.v4EyeOffset[0].y, -quad.v4EyeOffset[0].z};
            }
            quad.v4FovValid = true;
        }
        if (mv12::running()) {  // the multi-view service places off-axis box centres with the same FOV
            float t[2][4];
            fov_tangents(views[0].fov, t[0]);
            fov_tangents(views[1].fov, t[1]);
            mv12::eye_tangents(t);
        }
        // The gaze as views4 takes it (dead-zone, vertical offset, [quad] converge_m), but the box moves inside each
        // eye's image instead of a camera turning: its centre off the eye's forward axis, in the eye's NDC.
        if (!(experiment.gaze && gaze_skips_space(info->space, info->displayTime))) {
            float tan[2][2] = {};
            bool valid[2] = {};
            XrVector3f direction{0, 0, -1};
            GazeTraceFrame trace;
            GazeTraceFrame* const tracing = gaze_trace_on() ? &trace : nullptr;
            if (tracing)
                trace_begin(trace, 2, info, views);
            const bool gazing = pick_gaze(session, info, views, true, direction, tracing);
            const int offset = gazing ? experiment.gazeOffsetY : experiment.fixedOffsetY;
            const int offsetX = gazing ? experiment.gazeOffsetX : experiment.fixedOffsetX;
            aim_fixation(views, gazing, direction, offsetX, offset);
            bool fromGame = false;
            const double distance = converge_distance(fromGame);
            aim_boxes(views, gazing, direction, distance, tan, valid);
            if (distance > 0)
                convergence_note(distance, fromGame, tan);
            for (int e = 0; e < 2; ++e)
                if (!gazing && !valid[e] && (offset != 0 || offsetX != 0)) {  // the fixed box, moved off ahead
                    tan[e][0] = tan[e][1] = 0;
                    valid[e] = true;
                }
            float ndc[2][2] = {};
            for (int e = 0; e < 2; ++e) {
                if (!valid[e])
                    continue;
                offset_tan(tan[e], offsetX, offset);
                const XrFovf& f = views[e].fov;
                const float halfW = 0.5f * (std::tan(f.angleRight) - std::tan(f.angleLeft));
                const float halfH = 0.5f * (std::tan(f.angleUp) - std::tan(f.angleDown));
                if (halfW > 1e-4f && halfH > 1e-4f) {
                    ndc[e][0] = tan[e][0] / halfW;
                    ndc[e][1] = tan[e][1] / halfH;
                }
            }
            if (tracing)
                trace_end(trace, tan, valid, distance, fromGame);
            if (FocusImages* images = focus_images())
                images->set_gaze(ndc);
        }
    }
    if (experiment.focusOnly && capacity > 0 && XR_SUCCEEDED(r)) {  // each eye's view narrowed straight ahead
        for (uint32_t i = 0; i < *countOutput && i < capacity; ++i) {
            const XrFovf before = views[i].fov;
            narrow(views[i].fov.angleLeft, views[i].fov.angleRight, experiment.focusFraction);
            narrow(views[i].fov.angleDown, views[i].fov.angleUp, experiment.focus_y());
            if (!focusLogged)
                logf("experiment focus_only view=%u fov %.4f/%.4f/%.4f/%.4f -> %.4f/%.4f/%.4f/%.4f", i,
                     before.angleLeft, before.angleRight, before.angleUp, before.angleDown, views[i].fov.angleLeft,
                     views[i].fov.angleRight, views[i].fov.angleUp, views[i].fov.angleDown);
        }
        focusLogged = true;
    }
    if (capacity > 0 && sampled(++locates) && XR_SUCCEEDED(r))
        for (uint32_t i = 0; i < *countOutput && i < capacity; ++i)
            logf("xrLocateViews call=%llu config=%d time=%lld view=%u fov=%.4f/%.4f/%.4f/%.4f pos=%.4f,%.4f,%.4f",
                 static_cast<unsigned long long>(locates), info->viewConfigurationType,
                 static_cast<long long>(info->displayTime), i, views[i].fov.angleLeft, views[i].fov.angleRight,
                 views[i].fov.angleUp, views[i].fov.angleDown, views[i].pose.position.x, views[i].pose.position.y,
                 views[i].pose.position.z);
    if (stereo) {  // the eyes' poses as the game gets them: the vector helper's head (engine/vectors_service.h)
        float orientation[2][4], position[2][3];
        for (int e = 0; e < 2; ++e) {
            const XrPosef& p = views[e].pose;
            const float q[4] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
            const float t[3] = {p.position.x, p.position.y, p.position.z};
            std::memcpy(orientation[e], q, sizeof(q));
            std::memcpy(position[e], t, sizeof(t));
        }
        bool headLocked = false;  // a VIEW space: the poses carry no head motion (the scene space's are taken first)
        {
            std::lock_guard guard(headSpaces.mutex);
            headLocked =
                std::find(headSpaces.view.begin(), headSpaces.view.end(), info->space) != headSpaces.view.end();
        }
        simqvfr::vectors::note_eye_poses(orientation, position, headLocked);
    }
    if (stereo)  // the game's views as it gets them (adapter.h; the SCS DLSS probe's nudge test may move them)
        game->views_located(info, views, std::min(*countOutput, capacity));
    if (stereo && experiment.views4)  // last: the layer has read what it needs from the FOV (adapter.h)
        game->qvfr_jitter_views(views, std::min(*countOutput, capacity));
    return r;
}

}  // namespace

void dev_pose_set(bool on, float yawDeg, float pitchDeg) {
    if (!kDevBuild)
        return;
    devPoseYaw = yawDeg;
    devPosePitch = pitchDeg;
    if (on != devPoseOn.exchange(on))
        logf("dev pose: %s (yaw %.1f, pitch %.1f deg)", on ? "on" : "off", yawDeg, pitchDeg);
}

// views4: ACE's two "eyes" are each an outer plus a focus view wide and hold views 0+1 and 2+3 side
// by side (views4_layout.h). Submit views 0 and 1, the real eyes, as the projection views.
// Logs ACE's own submitted FOV next to the one the output is submitted with, once and on a change.
void log_submitted_fov(uint32_t eye, const XrFovf& submitted, const XrFovf& composed) {
    XrFovf& last = quad.v4LoggedGameFov[eye];
    const auto same = [](const XrFovf& a, const XrFovf& b, float eps) {
        return std::fabs(a.angleLeft - b.angleLeft) < eps && std::fabs(a.angleRight - b.angleRight) < eps &&
               std::fabs(a.angleUp - b.angleUp) < eps && std::fabs(a.angleDown - b.angleDown) < eps;
    };
    if (same(submitted, last, 0.002f))
        return;
    last = submitted;
    logf("views4: eye %u ACE submits FOV %.4f/%.4f/%.4f/%.4f, output submitted with %.4f/%.4f/%.4f/%.4f (its "
         "rendered projection)%s",
         eye, submitted.angleLeft, submitted.angleRight, submitted.angleUp, submitted.angleDown, composed.angleLeft, composed.angleRight,
         composed.angleUp, composed.angleDown, same(submitted, composed, 0.002f) ? "" : "  <-- DIFFERENT");
}

XrResult XRAPI_CALL layerLocateViews(XrSession session, const XrViewLocateInfo* info, XrViewState* state,
                                     uint32_t capacity, uint32_t* countOutput, XrView* views) {
    if (!cpu.realLocateViews)
        return locate_views(session, info, state, capacity, countOutput, views);
    const int64_t t0 = qpc_now();
    const XrResult r = locate_views(session, info, state, capacity, countOutput, views);
    cpu.locate.add(qpc_now() - t0);
    return r;
}

}  // namespace simqvfr::layer
