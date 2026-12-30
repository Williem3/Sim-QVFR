// xrEndFrame: the hook and end_frame, which hands each frame to the pipeline in use.
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include "engine/d3d12_multiview.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/periphery_mip.h"
#include "engine/upscale_service.h"
#include "engine/vectors_service.h"
#include "games/qvfr_off.h"
#include "log.h"
#include "probe/cpu_load.h"
#include "probe/cpu_placement.h"
#include "probe/cpu_isolation.h"
#include "probe/cpu_profile.h"
#include "probe/frame_parts.h"
#include "probe/d3d12_trace.h"
#include "probe/hang_watch.h"
#include "probe/pass_census.h"
#include "probe/pix_capture.h"
#include "probe/probe.h"
#include "xr.h"
#include "layer/layer.h"
#include "layer/frame_threads.h"

namespace simqvfr::layer {

XrResult XRAPI_CALL layerEndFrame(XrSession session, const XrFrameEndInfo* info) {
    frame_threads_note(FrameCall::kEnd);  // ([experiment] frame_threads_log: its summary said here)
    turbo_frame_ended();
    simqvfr::vectors::frame_ended();  // the vector helper's frame boundary (a view's consecutive calls)
    simqvfr::upscale::frame_ended();  // the upscaler service's: the jitter's phase, live settings, a view's history
    if (experiment.views4 || experiment.measure)
        gpu_watch_frame();
    deferred_destroys_frame_thread(GetCurrentThreadId());
    deferred_destroys_flush("at xrEndFrame on the frame thread");
    hang_watch_frame();
    cpu_profile_mark_frame();  // the game's frame ends here: a running capture's samples go to their frames
    cpu_load_render_thread(GetCurrentThreadId());
    cpu_placement_frame();  // which kind of core the render thread is on (read only)
    cpu_isolation_frame();  // [experiment] cpu_isolate: the render thread's core to itself, or the A/B's side
    cpu_profile_poll();
    frame_capture_poll();
    if ((experiment.views4 || experiment.measure) && cpu.msPerTick > 0) {
        const int64_t now = qpc_now();
        if (pacing.lastEnd && pacing.interval.size() < 4 * kCpuReportFrames)
            pacing.interval.push_back(static_cast<float>((now - pacing.lastEnd) * cpu.msPerTick));
        pacing.lastEnd = now;
    }
    osd_measure(info ? info->displayTime : 0);  // before the layer's own work in the frame
    XrResult r;
    if (!cpu.realEndFrame) {
        r = end_frame(session, info);
    } else {
        const int64_t t0 = qpc_now();
        r = end_frame(session, info);
        cpu.endFrame.add(qpc_now() - t0);
        if (endFrames % kCpuReportFrames == 0)
            report_cpu_times();
    }
    live_reload();
    size_sweep_tick();  // (after the ini's own changes: a step stands until the next)
    return r;
}

XrResult end_frame(XrSession session, const XrFrameEndInfo* frameInfo) {
    // The session check dropped the game's mod mid-session (an anti-cheat came up): QVFR off from this frame, as a
    // refused start leaves it, so the game's own frames go to the headset as it submits them.
    if (games::qvfr_dropped() && (experiment.views4 || experiment.replayCompose)) {
        experiment.views4 = experiment.views4Compose = experiment.views4ComposeD3D11 = experiment.replayCompose = false;
        log_line("frame: QVFR off for the rest of the session (the game's mod was dropped): the game's frames go to the "
                 "headset as it submits them");
    }
    XrFrameEndInfo withMenu{};
    std::vector<const XrCompositionLayerBaseHeader*> menuLayers;
    // The image the game submits (its projection views): the multi-view service traces its final pass back from it.
    if (frameInfo && mv12::running()) {
        mv12::SubmittedView views[2];
        mv12::MsaaVectorsEye eyes[2];  // ([experiment] framegen_msaa_vectors: the poses the frame was rendered with)
        uint32_t n = 0;
        for (uint32_t i = 0; i < frameInfo->layerCount && !n; ++i) {
            const XrCompositionLayerBaseHeader* layer = frameInfo->layers[i];
            if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            for (uint32_t v = 0; v < proj->viewCount && v < 2; ++v) {
                const XrSwapchainSubImage& sub = proj->views[v].subImage;
                const XrPosef& pose = proj->views[v].pose;
                const XrFovf& fov = proj->views[v].fov;
                eyes[n] = {{pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                           {pose.position.x, pose.position.y, pose.position.z},
                           {std::tan(fov.angleLeft), std::tan(fov.angleRight), std::tan(fov.angleUp),
                            std::tan(fov.angleDown)}};
                views[n++] = {static_cast<const void*>(sub.swapchain), sub.imageRect.offset.x, sub.imageRect.offset.y,
                              sub.imageRect.extent.width, sub.imageRect.extent.height};
            }
        }
        if (n == 2) mv12::msaa_vectors_frame(eyes);  // (off: one load; on: our list before the layer's own work)
        mv12::object_motion_frame();                 // ([experiment] ace_object_motion_log; off: one load)
        mv12::submitted(views, n);
    }
    hang_watch_stage("overlay and menu: before");
    const XrFrameEndInfo* info;
    {
        FramePartTimer part(FramePart::menu);
        info = menu_frame(session, frameInfo, withMenu, menuLayers);
    }
    hang_watch_stage("overlay and menu: done");
    ++endFrames;
    // The API path's gaze: ACE attaches its action sets (and the layer's gaze with them) at start-up, but not on every
    // launch (the 18:38 run: none in over two minutes); five seconds in, the layer attaches its own.
    if (experiment.replayCompose && endFrames == 450)
        gaze_attach_alone(session);
    // For the launcher's Resolution card: ACE's Four views keep the periphery at its launch size until the next launch
    // (0), or with the core's live eyes take it live from there down (1), the launch size held now (2: the headset
    // menu says why). Said on each change, looked at every 90 frames.
    if (experiment.replayCompose && (endFrames == 1 || endFrames % 90 == 0) && mv12::running()) {
        const mv12::LiveEyesState st = mv12::live_eyes_state();
        const int peripheryLive = !st.offered ? 0 : st.seen && st.hold == 0 ? 1 : 2;
        static int told = -1;
        if (peripheryLive != told) {
            told = peripheryLive;
            runtime_info(L"launch_periphery_live", std::to_wstring(peripheryLive));
            logf("frame: four views: the periphery %s (told the launcher)",
                 peripheryLive == 0   ? "stays at its launch size until the next launch"
                 : peripheryLive == 1 ? "is live below its launch size (above it: the next launch)"
                             : (std::string("is live below its launch size once nothing holds it; held now: ") +
                                (st.seen ? mv12::live_hold_name(static_cast<mv12::LiveHold>(st.hold)) : "no frame yet"))
                                   .c_str());
        }
    }
    if (experiment.pixCaptureFrame || experiment.pixCaptureHotkey)
        pix_capture_frame(endFrames);
    if (sampled(endFrames)) {
        logf("xrEndFrame frame=%llu time=%lld layers=%u", static_cast<unsigned long long>(endFrames),
             static_cast<long long>(info->displayTime), info->layerCount);
        for (uint32_t i = 0; i < info->layerCount; ++i) {
            const XrCompositionLayerBaseHeader* layer = info->layers[i];
            if (layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                logf("  layer %u type=%d flags=0x%llx", i, layer->type,
                     static_cast<unsigned long long>(layer->layerFlags));
                continue;
            }
            auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            for (uint32_t v = 0; v < proj->viewCount; ++v) {
                const XrSwapchainSubImage& s = proj->views[v].subImage;
                const auto* chained = static_cast<const XrBaseInStructure*>(proj->views[v].next);
                logf("  projection view %u swapchain=%p rect=%d,%d %dx%d array=%u next=%d", v,
                     static_cast<void*>(s.swapchain), s.imageRect.offset.x, s.imageRect.offset.y,
                     s.imageRect.extent.width, s.imageRect.extent.height, s.imageArrayIndex,
                     chained ? chained->type : 0);
            }
        }
    }
    if (experiment.probes) {
        probe_frame_end();
        d3d12_trace_frame_end(probe_sequence_active());
    }
    if (experiment.passCensus)
        pass_census_frame_end();
    if (experiment.replayProbe)
        if (FocusImages* images = focus_images()) {
            images->frame_end();
            if (experiment.apiPath && images->take_off_notice())  // the game's QVFR turned itself off (ACE's fingerprints)
                games::qvfr_off(games::QvfrOffReason::GameBuild,
                                std::strcmp(game->info()->id, "ace") == 0
                                    ? "an ACE fingerprint failed while running (the log's 'ace fingerprint:' line names it)"
                                    : "the mod's focus images turned themselves off while running (its log lines say why)");
        }
    {
        FramePartTimer part(FramePart::gameEnd);
        game->frame_end();
    }
    if (experiment.views4) {
        {
            FramePartTimer part(FramePart::qvfrEnd);
            game->qvfr_frame_end();
        }
        FramePartTimer part(FramePart::submit);
        return views4_submit(session, info);
    }
    if (experiment.replayCompose)  // P3: the composed output in place of ACE's eyes (views4's submission)
        return views4_submit(session, info);
    if (experiment.measure && experiment.gpuFrameTiming && !measuredEyeChain.load(std::memory_order_relaxed))
        for (uint32_t i = 0; i < info->layerCount; ++i)
            if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
                if (proj->viewCount && proj->views[0].subImage.swapchain) {
                    measuredEyeChain = proj->views[0].subImage.swapchain;
                    logf("views4 gpu: baseline: ACE's frame ends at the release of swapchain %p (its projection layer)",
                         static_cast<void*>(proj->views[0].subImage.swapchain));
                }
                break;
            }
    const XrFrameEndInfo* adjusted = game->adjust_frame_end(info, next.EnumerateSwapchainImages);
    hang_watch_stage("the runtime's xrEndFrame");
    const XrResult result = next.EndFrame(session, adjusted);
    hang_watch_stage("after xrEndFrame");
    return result;
}

}  // namespace simqvfr::layer
