// Frame generation's slot between (layer/framegen/state.h): the kept frame copied or warped into the layer's own
// chains (copy_kept) and submitted to the runtime (end_generated), and the slot's diagnostic ring.
#include "layer/framegen/state.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "engine/context_hooks.h"
#include "engine/d3d11_state.h"
#include "log.h"
#include "layer/frame_latency.h"

namespace simqvfr::layer {

namespace framegen_impl {

namespace {

// The kept frame's projection views copied into the layer's own chains, pointed at them (a view that can't be:
// left on its own chain's last image). Under fg.mutex, on the game's thread.
void copy_kept(XrSession session) {
    if (framegen_d3d12_native_active()) {
        copy_kept_native_d3d12();
        return;
    }
    KeptFrame& k = fg.kept;
    if (k.sources.empty())
        return;
    // D3D11 Picture Perfect (Interpolate): present held real frame N on the intermediate slot (falls back to
    // extrapolation on a late-frame cover or if history was reset).
    if (!framegen_d3d12_active() && warpSettings.mode == FramegenMode::Interpolate && k.interpHeld && !fg.cover) {
        if (d3d11_present_held(k))
            return;
    }
    ID3D11Device* device = session_device();
    if (!device) {
        fg.copyFallbacks += k.sources.size();
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;  // the game adapter's context hooks don't take the layer's copies for the game's
    const bool on12 = framegen_d3d12_active();
    // The slot's parts timed (the D3D12 backend: its own context; framegen: cost), from before the inputs' acquire.
    if (on12) {
        const Fg12Own own(kFg12OwnCost);  // (D3D11On12: the multi-view service passes its D3D12 work through)
        cost_begin(device, context.Get());
    }
    const bool trimFlush = on12 && trim_on(warpSettings.trimFlush);
    const bool trimGuard = on12 && trim_on(warpSettings.trimGuard);
    if (on12) {  // D3D12: what the slot reads, acquired for the D3D11 work (framegen_d3d12.h)
        std::vector<ID3D11Resource*> used;
        for (const KeptFrame::Source& s : k.sources) {
            used.push_back(s.image.Get());
            for (ID3D11ShaderResourceView* v : {s.motion.Get(), s.depth.Get(), s.focusMotion.Get(), s.focusDepth.Get(),
                                                s.reactive.Get(), s.focusReactive.Get(), s.glassOpaque.Get(),
                                                s.glassComposed.Get(), s.focusGlassOpaque.Get(), s.focusGlassComposed.Get()})
                if (v) {
                    Microsoft::WRL::ComPtr<ID3D11Resource> r;
                    v->GetResource(&r);
                    used.push_back(r.Get());  // (held by the view)
                }
        }
        framegen_d3d12_slot_begin(used);
    }
    const int64_t t0 = fg_qpc_ns();
    const int timing = gpu_timing_start(fg.gpu, device, context.Get());
    // The extrapolation: under a guard of the game's state (its draws on the game's context), its counts zeroed.
    bool anyWarp = false;
    for (const KeptFrame::Source& s : k.sources)
        anyWarp |= s.warp;
    anyWarp = anyWarp && warp_ready(device);
    std::optional<D3D11StateGuard> guard;
    if (anyWarp && trimGuard) {
        // framegen_trim_guard: the D3D11On12 context is the layer's own (nothing of the game's on it): cleared, not
        // saved and restored.
        context->ClearState();
        warp_counts_read(context.Get());
        static const uint32_t zero[kWarpCountsTotal] = {};
        context->UpdateSubresource(fg.warp.counts.Get(), 0, nullptr, zero, 0, 0);
    } else if (anyWarp) {
        d3d11_state::Spec spec;
        spec.parts = d3d11_state::kAll;
        spec.vsCb = spec.psCb = spec.csCb = {0, D3D11StateGuard::kCbs};
        spec.vsSrv = spec.psSrv = spec.csSrv = {0, D3D11StateGuard::kSrvs};
        spec.vsSamplers = spec.psSamplers = spec.csSamplers = {0, D3D11StateGuard::kSamplers};
        spec.csUavs = {0, D3D11StateGuard::kUavs};
        spec.instances = true;
        spec.emptyRects = true;
        spec.unbindFirst = true;
        guard.emplace(context.Get(), spec);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->RSSetState(nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        warp_counts_read(context.Get());
        static const uint32_t zero[kWarpCountsTotal] = {};  // the whole counts buffer (counters and histogram)
        context->UpdateSubresource(fg.warp.counts.Get(), 0, nullptr, zero, 0, 0);
    }
    // The composed eyes warped in place: into the output chain's next image, each at its place there, from the image
    // frame N composed (the chain's last released: a round robin never hands it out next). No chain of the layer's own
    // for them (~0.8 GB less at a 130% output).
    std::vector<KeptFrame::Source*> inPlace;
    if (anyWarp)
        for (KeptFrame::Source& s : k.sources)
            if (s.warp && s.original.imageArrayIndex == 0)
                inPlace.push_back(&s);
    // The slot's last GPU commands: this slot's counts copied for their read-back, the timers ended. Once; with
    // framegen_trim_flush before the output's release (its flush then the slot's only one), else at the slot's end.
    bool finished = false;
    const auto finish = [&] {
        if (finished)
            return;
        finished = true;
        if (anyWarp) {  // this slot's counts, read back a few slots on
            WarpPass& w = fg.warp;
            if (!w.pending[w.next]) {
                context->CopyResource(w.read[w.next].Get(), w.counts.Get());
                w.readSeq[w.next] = fg.ringCount;  // this slot's ring entry (ring_add after the runtime's xrEndFrame)
                w.pending[w.next] = true;
                w.next = (w.next + 1) % WarpPass::kReads;
            }
        }
        cost_mark(kCostCounts);
        gpu_timing_end(fg.gpu, context.Get(), timing);
        cost_end();
    };
    if (!inPlace.empty()) {
        const XrSwapchain out = inPlace[0]->original.swapchain;
        ID3D11Texture2D* target = nullptr;
        bool sameChain = true;
        for (const KeptFrame::Source* s : inPlace)
            sameChain &= s->original.swapchain == out;
        if (sameChain && (target = on12 ? framegen_d3d12_acquire(out) : v4d3d11_framegen_acquire(out)) != nullptr) {
            cost_mark(kCostSetup);
            for (KeptFrame::Source* s : inPlace) {
                const XrRect2Di& r = s->original.imageRect;
                if (!warp_draw(device, context.Get(), *s, target, s->format, r.offset.x, r.offset.y)) {
                    // Frame N's eye copied to its place instead: the chain's next image is what the runtime shows now.
                    const D3D11_BOX box{static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                        static_cast<UINT>(r.offset.x + r.extent.width),
                                        static_cast<UINT>(r.offset.y + r.extent.height), 1};
                    context->CopySubresourceRegion(target, 0, static_cast<UINT>(r.offset.x),
                                                   static_cast<UINT>(r.offset.y), 0, s->image.Get(), 0, &box);
                    ++fg.warp.unwarped;
                    s->inPlace = true;  // its view keeps its rect, in the same chain
                    if (on12)
                        framegen_d3d12_in_place(false);
                    continue;
                }
                auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
                XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
                sub.imageRect = {r.offset, {s->dstW, s->dstH}};  // the same chain, its next image
                s->inPlace = true;
                ++fg.warp.inPlace;
                if (on12)
                    framegen_d3d12_in_place(true);
            }
            if (on12 && trimFlush)
                finish();  // the slot's last commands go with the release's flush (framegen_trim_flush)
            if (on12)
                framegen_d3d12_release(out);  // the slot's work flushed to the game's queue first
            else
                v4d3d11_framegen_release(out);
        } else if (on12) {
            framegen_d3d12_skipped(sameChain ? nullptr : "the eyes in more than one chain", inPlace.size());
            for (KeptFrame::Source* s : inPlace)
                s->inPlace = true;  // counted here, not again below
        }
    }
    // D3D12: no swapchain of the layer's own (it would be a D3D11 one): a view not drawn in place is frame N's again.
    if (on12)
        for (const KeptFrame::Source& s : k.sources)
            if (!s.inPlace)
                framegen_d3d12_skipped(s.warp ? "the warp not ready (its shaders or resources)"
                                              : "no vectors of its frame (none from the game's mod, or not fresh)");
    // Per format: the views side by side.
    std::vector<int64_t> formats;
    for (const KeptFrame::Source& s : k.sources)
        if (!s.inPlace && std::find(formats.begin(), formats.end(), s.format) == formats.end())
            formats.push_back(s.format);
    for (const int64_t format : on12 ? std::vector<int64_t>{} : formats) {
        uint32_t w = 0, h = 0;
        std::vector<KeptFrame::Source*> group;
        for (KeptFrame::Source& s : k.sources) {
            if (s.format != format || s.inPlace)
                continue;
            D3D11_TEXTURE2D_DESC desc;
            s.image->GetDesc(&desc);
            const XrRect2Di& r = s.original.imageRect;
            const bool fits = desc.SampleDesc.Count == 1 && r.offset.x >= 0 && r.offset.y >= 0 && r.extent.width > 0 &&
                              r.extent.height > 0 && static_cast<UINT>(r.offset.x + r.extent.width) <= desc.Width &&
                              static_cast<UINT>(r.offset.y + r.extent.height) <= desc.Height &&
                              s.original.imageArrayIndex < desc.ArraySize;
            if (!fits) {
                ++fg.copyFallbacks;
                continue;
            }
            group.push_back(&s);
            const bool warps = anyWarp && s.warp;  // warped at its native size; else copied as it is
            w += static_cast<uint32_t>(warps ? s.dstW : r.extent.width);
            h = std::max(h, static_cast<uint32_t>(warps ? s.dstH : r.extent.height));
        }
        if (group.empty())
            continue;
        OwnChain* c = own_chain(session, format, w, h);
        uint32_t index = 0;
        if (!c || acquire_wait(c->chain, c->pending, kImageWaitNs, kImageWaitTries, index, "framegen: image wait") !=
                      XR_SUCCESS) {
            fg.copyFallbacks += group.size();
            continue;
        }
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (index >= c->images.size()) {
            next.ReleaseSwapchainImage(c->chain, &release);
            fg.copyFallbacks += group.size();
            continue;
        }
        int32_t x = 0;
        for (KeptFrame::Source* s : group) {
            D3D11_TEXTURE2D_DESC desc;
            s->image->GetDesc(&desc);
            const XrRect2Di& r = s->original.imageRect;
            const D3D11_BOX box{static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                static_cast<UINT>(r.offset.x + r.extent.width),
                                static_cast<UINT>(r.offset.y + r.extent.height), 1};
            const bool warped = anyWarp && s->warp && warp_draw(device, context.Get(), *s, c->images[index], format, x, 0);
            if (!warped) {
                context->CopySubresourceRegion(c->images[index], 0, static_cast<UINT>(x), 0, 0, s->image.Get(),
                                               D3D11CalcSubresource(0, s->original.imageArrayIndex, desc.MipLevels), &box);
                if (anyWarp && s->warp)
                    ++fg.warp.unwarped;
            }
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
            XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
            sub.swapchain = c->chain;
            const XrExtent2Di extent = warped ? XrExtent2Di{s->dstW, s->dstH} : r.extent;
            sub.imageRect = {{x, 0}, extent};
            sub.imageArrayIndex = 0;
            x += extent.width;
            c->idleSlots = 0;
            ++fg.copied;
        }
        next.ReleaseSwapchainImage(c->chain, &release);
    }
    if (!finished)
        cost_mark(kCostRelease);  // (the release before the flush, when the slot's commands come after it)
    finish();
    // D3D12: anything still acquired released, the rest of the slot flushed (framegen_trim_flush: no flush when nothing
    // came after the release's own)
    framegen_d3d12_slot_end(trimFlush);
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
}

// The slot between: the kept frame copied and submitted at `displayTime`. Under fg.mutex.
// A slot's change of frame N's image, as the ring line prints it.
std::string changed_text(const Framegen::SlotRecord& r) {
    if (r.sampled <= 0)
        return "not read";
    char t[96];
    std::snprintf(t, sizeof(t), "%.2f%% (periphery %.2f%%, focus box %.2f%% of all counted)",
                  100.0 * static_cast<double>(r.changedOuter + r.changedFocus) / static_cast<double>(r.sampled),
                  100.0 * static_cast<double>(r.changedOuter) / static_cast<double>(r.sampled),
                  100.0 * static_cast<double>(r.changedFocus) / static_cast<double>(r.sampled));
    return t;
}

}  // namespace

// One slot's record as a log line.
void log_slot(const char* why, const Framegen::SlotRecord& r) {
    const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    if (r.missed) {
        logf("framegen %s: t %lld ms: missed slot (nothing generated); frame N shown at %.2f ms, N-1 %.2f ms before it",
             why, static_cast<long long>(r.atMs), ms(r.real), ms(r.real - r.previousReal));
        return;
    }
    logf("framegen %s%s: t %lld ms: slot %.2f ms past frame N (N-1 -> N %.2f ms by display, %.2f ms by the game's frame "
         "starts); fraction %.3f (by display %.3f); head %.2f deg, %.1f mm; eyes %d (focus's own vectors %d, UI mask %d, "
         "colour check %d, head drawn %d, reactive mask %d); slot GPU %.2f ms; changed %s; submitted %.2f ms after its "
         "wake-up (frame N %.2f), the runtime's next slot %.2f periods on; images: into %d from frame N's %d, sums %llu / %llu",
         why, r.cover ? " (a late-frame cover)" : "", static_cast<long long>(r.atMs), ms(r.slot - r.real),
         ms(r.real - r.previousReal), ms(r.gameIntervalNs),
         r.fraction, r.displayFraction, r.turnDeg, r.moveMm, r.eyes, r.focusOwn, r.uiMask, r.colourCheck, r.headed, r.reactive,
         r.slotGpuMs, changed_text(r).c_str(), r.afterWakeMs, r.realAfterWakeMs, r.nextPeriods, r.genIndex, r.frameIndex,
         static_cast<unsigned long long>(r.genSum), static_cast<unsigned long long>(r.frameSum));
}

// Into the ring; an odd one (a fraction 0.1 off a half, by display or used; a head turn over 2 degrees) logged at once,
// the first kOddLogged of the session.
void ring_add(const Framegen::SlotRecord& r) {
    fg.ring[fg.ringCount % Framegen::kRing] = r;
    fg.ringNext = static_cast<int>((fg.ringCount + 1) % Framegen::kRing);
    ++fg.ringCount;
    constexpr int kOddLogged = 50;
    const bool odd = !r.missed && !r.cover &&
                     (std::fabs(r.fraction - 0.5f) > 0.1f || std::fabs(r.displayFraction - 0.5f) > 0.1f || r.turnDeg > 2.0f);
    if (odd && fg.oddLogged < kOddLogged) {
        ++fg.oddLogged;
        log_slot("odd slot", r);
    }
}

XrResult end_generated(XrSession session, XrTime displayTime) {
    const float displayFraction = warp_fraction(displayTime, fg.realTime, fg.previousRealTime);
    const int64_t rawBeginInterval =
        fg.beginNs > fg.previousBeginNs && fg.previousBeginNs > 0 ? fg.beginNs - fg.previousBeginNs : 0;
    const int64_t medianBegin = fg.beginIntervals.median();
    float modFrameTimeMs = 0;
    for (const KeptFrame::Source& s : fg.kept.sources)
        if (s.warp && s.frameTimeMs > 0) {
            modFrameTimeMs = s.frameTimeMs;
            break;
        }
    const int64_t gameInterval = warp_game_interval_ns(modFrameTimeMs, medianBegin > 0 ? medianBegin : rawBeginInterval);
    if (!fg.frameTimeSourceLogged && gameInterval > 0) {
        fg.frameTimeSourceLogged = true;
        logf("framegen: push fraction step source: %s (%.2f ms)",
             modFrameTimeMs >= 2.0f && modFrameTimeMs <= 100.0f ? "mod frameTimeMs" : "5-frame median of xrBeginFrame",
             static_cast<double>(gameInterval) / 1e6);
    }
    // A late-frame cover (the pacer's): the slot past the one right after frame N's display time.
    const int64_t period = fg.osdPeriodNs.load(std::memory_order_relaxed);
    const int64_t slotPast = fg.realTime > 0 ? displayTime - fg.realTime : 0;
    fg.cover = period > 0 && slotPast > period + period / 2;
    fg.fraction = fg.cover                    ? warp_fraction_cover(slotPast, gameInterval)
                  : warpSettings.gameFraction ? warp_fraction_game(slotPast, gameInterval)
                                              : displayFraction;
    frame_latency_generated(displayTime, fg.beginNs, static_cast<int64_t>(fg.fraction * static_cast<double>(gameInterval)));
    if (fg.cover) {
        ++fg.coverSlots;
        fg.coverFractionSum += fg.fraction;
        fg.coverAt = displayTime;
    }
    fg.current = Framegen::SlotRecord{};
    fg.current.slot = displayTime;
    fg.current.real = fg.realTime;
    fg.current.previousReal = fg.previousRealTime;
    fg.current.gameIntervalNs = gameInterval;
    fg.current.fraction = fg.fraction;
    fg.current.displayFraction = displayFraction;
    fg.current.cover = fg.cover;
    fg.warp.fractionSum += fg.fraction;
    fg.warp.fractionMin = std::min(fg.warp.fractionMin, static_cast<double>(fg.fraction));
    fg.warp.fractionMax = std::max(fg.warp.fractionMax, static_cast<double>(fg.fraction));
    ++fg.warp.fractions;
    fg.slotPoseValid = false;
    if (warpSettings.head && warpSettings.mode != FramegenMode::Copy) {
        // The slot's predicted eye poses, in the space of the kept frame's (first) projection layer.
        XrSpace space = XR_NULL_HANDLE;
        for (const XrCompositionLayerBaseHeader* l : fg.kept.layers)
            if (l && l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && space == XR_NULL_HANDLE)
                space = reinterpret_cast<const XrCompositionLayerProjection*>(l)->space;
        if (space != XR_NULL_HANDLE) {
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = displayTime;
            li.space = space;
            XrViewState vs{XR_TYPE_VIEW_STATE};
            XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            uint32_t count = 0;
            const XrResult lr = next.LocateViews(session, &li, &vs, 2, &count, views);
            const XrViewStateFlags need = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
            if (XR_SUCCEEDED(lr) && count == 2 && (vs.viewStateFlags & need) == need) {
                fg.slotPose[0] = views[0].pose;
                fg.slotPose[1] = views[1].pose;
                fg.slotPoseValid = true;
            } else if (!fg.headLocateLogged) {
                fg.headLocateLogged = true;
                logf("framegen: the slot's eye poses couldn't be located (%d, %u views, flags 0x%llx): those slots go out "
                     "with frame N's pose, the runtime reprojecting the head",
                     lr, count, static_cast<unsigned long long>(vs.viewStateFlags));
            }
        }
    }
    for (KeptFrame::Source& s : fg.kept.sources)
        s.headed = false;  // warp_draw says which this slot's are
    copy_kept(session);
    // The eyes warped to the slot's pose go out with it (the runtime's own correction then only the prediction's); the
    // others with frame N's own (a slot before may have changed it).
    for (const KeptFrame::Source& s : fg.kept.sources)
        if (s.warp && s.view < 2 && s.layer < fg.kept.layers.size()) {
            auto* proj = const_cast<XrCompositionLayerProjection*>(
                reinterpret_cast<const XrCompositionLayerProjection*>(fg.kept.layers[s.layer]));
            if (s.view >= proj->viewCount)
                continue;
            XrPosef& pose = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s.view].pose;
            if (s.headed) {
                pose = fg.slotPose[s.view];
            } else {
                pose.orientation = {s.orientation[0], s.orientation[1], s.orientation[2], s.orientation[3]};
                pose.position = {s.position[0], s.position[1], s.position[2]};
            }
        }
    // A chain of the layer's own not used for kIdleSlots slots (the eyes warped in place; the menus' left behind):
    // retired, its memory back.
    constexpr int kIdleSlots = 900;
    for (auto it = fg.own.begin(); it != fg.own.end();) {
        if (it->chain && ++it->idleSlots > kIdleSlots && !it->pending.acquired) {
            logf("framegen: swapchain %p %ux%u unused for %d slots: let go of", static_cast<void*>(it->chain), it->width,
                 it->height, kIdleSlots);
            fg.retired.push_back({it->chain, 8});
            it = fg.own.erase(it);
        } else {
            ++it;
        }
    }
    XrFrameEndInfo info = fg.kept.info;
    info.displayTime = displayTime;
    const XrResult r = next.EndFrame(session, &info);
    // Retired chains go once the runtime is surely done with them.
    for (auto it = fg.retired.begin(); it != fg.retired.end();) {
        if (--it->frames <= 0) {
            next.DestroySwapchain(it->chain);
            it = fg.retired.erase(it);
        } else {
            ++it;
        }
    }
    fg.current.atMs = static_cast<int64_t>(static_cast<double>(qpc_now()) * cpu.msPerTick);
    fg.current.slotGpuMs = fg.gpu.lastMs;
    if (const int64_t lead = fg.pacer.lead(); lead > 0)  // the wake-up: display time less the runtime's usual lead
        fg.current.afterWakeMs = static_cast<double>(lead - (displayTime - fg_qpc_ns())) / 1e6;
    fg.current.realAfterWakeMs = fg.realAfterWakeMs;
    ring_add(fg.current);
    if (XR_SUCCEEDED(r)) {
        fg.osdGenerated.fetch_add(1, std::memory_order_relaxed);
        const int64_t slotPeriod = displayTime - fg.realTime;  // a slot one period past its real frame (2x)
        if (!fg.cover && fg.realTime > 0 && slotPeriod > 2'000'000 && slotPeriod < 50'000'000)  // (a cover's is two)
            fg.osdPeriodNs.store(slotPeriod, std::memory_order_relaxed);
        if (fg.gpu.lastMs > 0) {
            const double was = fg.osdSlotGpuMs.load(std::memory_order_relaxed);
            fg.osdSlotGpuMs.store(was < 0 ? fg.gpu.lastMs : 0.9 * was + 0.1 * fg.gpu.lastMs, std::memory_order_relaxed);
        }
    }
    if (XR_FAILED(r))
        logf("framegen: the runtime refused the generated frame (%d)", r);
    else if (!fg.loggedFirst) {
        fg.loggedFirst = true;
        logf("framegen: first generated frame (%u layers, %zu projection views copied into the layer's own chains)",
             info.layerCount, fg.kept.sources.size());
    }
    return r;
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
