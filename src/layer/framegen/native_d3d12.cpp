// Frame generation on the native D3D12 warp (layer/framegen/state.h, layer/framegen_d3d12.h): each eye's inputs for
// the dedicated queue, and the kept frame's slot between made there.
#include "layer/framegen/state.h"

#include <vector>

#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

// Builds NativeD3D12WarpEye descriptors for either extrapolation (copy_kept_native_d3d12) or bidirectional
// interpolation (framegen_keep).
bool build_native_d3d12_eyes(KeptFrame& k, XrTime thisRealTime, XrTime prevRealTime, float fraction, bool forInterp,
                             std::vector<KeptFrame::Source*>& inPlace, XrSwapchain& outChain,
                             std::vector<NativeD3D12WarpEye>& eyes) {
    inPlace.clear();
    eyes.clear();
    outChain = XR_NULL_HANDLE;
    if (k.sources.empty())
        return false;
    for (KeptFrame::Source& s : k.sources)
        if (s.warp && s.image12 && s.motion12 && s.original.imageArrayIndex == 0)
            inPlace.push_back(&s);
    if (inPlace.empty()) {
        if (!forInterp) {
            for (const KeptFrame::Source& s : k.sources)
                framegen_d3d12_skipped(s.warp ? "no native D3D12 image or motion resource"
                                              : "no vectors of its frame (none from the game's mod, or not fresh)");
        }
        return false;
    }
    if (inPlace.size() > 2) {
        if (!forInterp)
            framegen_d3d12_skipped("more than two eyes in a native D3D12 slot", inPlace.size());
        return false;
    }
    outChain = inPlace[0]->original.swapchain;
    for (const KeptFrame::Source* s : inPlace)
        if (s->original.swapchain != outChain) {
            if (!forInterp)
                framegen_d3d12_skipped("the eyes in more than one chain", inPlace.size());
            return false;
        }
    const auto headConstants = [](WarpConstants& c, const WarpHead& h, const float (&tan)[4], float vecW, float vecH,
                                  unsigned texW, unsigned texH, float jx, float jy) {
        c.hmMisc[0] = h.on && texW && texH && vecW > 0 && vecH > 0 ? 1.0f : 0.0f;
        if (c.hmMisc[0] <= 0)
            return;
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hm0 : r == 1 ? c.hm1 : c.hm2;
            row[0] = h.turn[r * 3], row[1] = h.turn[r * 3 + 1], row[2] = h.turn[r * 3 + 2], row[3] = h.move[r];
        }
        std::memcpy(c.hmTan, tan, sizeof(c.hmTan));
        std::memcpy(c.hmPrev, h.prevTan, sizeof(c.hmPrev));
        c.hmSize[0] = vecW / static_cast<float>(texW), c.hmSize[1] = vecH / static_cast<float>(texH);
        c.hmSize[2] = vecW, c.hmSize[3] = vecH;
        c.hmMisc[1] = jx, c.hmMisc[2] = jy;
    };
    WarpPass& w = fg.warp;
    const WarpThresholds thr = warp_thresholds(warpSettings.suppression);
    const int headMode = warpSettings.headRemoval;
    eyes.reserve(inPlace.size());
    for (KeptFrame::Source* sp : inPlace) {
        KeptFrame::Source& s = *sp;
        const D3D12_RESOURCE_DESC desc = s.image12->GetDesc();
        const WarpGeometry& g = s.geometry;
        const Vec2 scale = warp_vector_scale(g);
        const int e = static_cast<int>(s.view & 1);
        const XrRect2Di& r = s.original.imageRect;

        NativeD3D12WarpEye ne{};
        ne.eye = e;
        ne.frameN = s.image12.Get();
        ne.format = s.format;
        ne.dstX = r.offset.x, ne.dstY = r.offset.y, ne.dstW = s.dstW, ne.dstH = s.dstH;
        ne.srcX = r.offset.x, ne.srcY = r.offset.y, ne.srcW = r.extent.width, ne.srcH = r.extent.height;
        ne.motion = s.motion12.Get();
        ne.depth = s.depth12.Get();
        ne.motionState = s.motionState;
        ne.depthState = s.depthState;
        ne.texW = s.texW, ne.texH = s.texH;
        ne.focus = s.focusMotion12 != nullptr && s.focusTexW && s.focusTexH;
        ne.focusMotion = s.focusMotion12.Get();
        ne.focusDepth = s.focusDepth12.Get();
        ne.focusMotionState = s.focusMotionState;
        ne.focusDepthState = s.focusDepthState;
        ne.focusTexW = s.focusTexW, ne.focusTexH = s.focusTexH;
        ne.reactive = s.reactive12.Get();
        ne.focusReactive = ne.focus ? s.focusReactive12.Get() : nullptr;
        ne.reactiveState = s.reactiveState;
        ne.focusReactiveState = s.focusReactiveState;
        ne.glassOpaque = s.glassOpaque12.Get();
        ne.glassComposed = s.glassComposed12.Get();
        ne.focusGlassOpaque = ne.focus ? s.focusGlassOpaque12.Get() : nullptr;
        ne.focusGlassComposed = ne.focus ? s.focusGlassComposed12.Get() : nullptr;
        ne.glassState = s.glassState;
        ne.focusGlassState = s.focusGlassState;
        ne.realTime = thisRealTime;
        ne.previousRealTime = prevRealTime;
        std::memcpy(ne.orientation, s.orientation, sizeof(ne.orientation));
        ne.lumaW = (static_cast<unsigned>(g.outW) + 1) / 2;
        ne.lumaH = (static_cast<unsigned>(g.outH) + 1) / 2;

        WarpConstants c{};
        std::memcpy(c.outTan, g.outTan, sizeof(c.outTan));
        std::memcpy(c.outerTan, g.outerTan, sizeof(c.outerTan));
        c.size[0] = g.outW, c.size[1] = g.outH, c.size[2] = static_cast<float>(s.texW), c.size[3] = static_cast<float>(s.texH);
        c.src[0] = static_cast<float>(r.offset.x), c.src[1] = static_cast<float>(r.offset.y);
        c.src[2] = static_cast<float>(desc.Width), c.src[3] = static_cast<float>(desc.Height);
        c.dst[0] = static_cast<float>(r.offset.x), c.dst[1] = static_cast<float>(r.offset.y);
        c.dsz[0] = static_cast<float>(s.dstW), c.dsz[1] = static_cast<float>(s.dstH);
        c.dst[2] = g.outW * static_cast<float>(std::clamp(warpSettings.motionLimitPercent, 1, 50)) / 100.0f;
        c.dst[3] = fraction;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio;
        c.thr[3] = thr.on && warpSettings.softBlend ? 1.0f : 0.0f;
        c.misc[0] = scale.x, c.misc[1] = scale.y, c.misc[2] = static_cast<float>(warpSettings.debug), c.misc[3] = s.depthTerms[0];
        c.misc2[0] = s.depthTerms[1], c.misc2[1] = kWarpStill, c.misc2[2] = s.depthReversed ? 1.0f : 0.0f;
        c.jit[0] = s.jitter[0], c.jit[1] = s.jitter[1];
        const WarpHead& outerHead = headMode == 6 ? s.headSwapped : s.head;
        const WarpHead& focusHead = headMode == 6 ? s.focusHeadSwapped : s.focusHead;
        headConstants(c, outerHead, g.outerTan, g.vecW, g.vecH, s.texW, s.texH, s.jitter[0], s.jitter[1]);
        warp_head_removal_scale(headMode, c.hmVar[0], c.hmVar[1]);
        c.hmVar[2] = headMode != 0 ? 1.0f : 0.0f;
        if (headMode == 6)
            c.hmVar[0] = c.hmVar[1] = 1;
        ne.pushOuter = c;

        if (ne.focus) {
            WarpConstants fc = c;
            fc.size[2] = static_cast<float>(s.focusTexW), fc.size[3] = static_cast<float>(s.focusTexH);
            fc.misc[0] = s.focusScale[0], fc.misc[1] = s.focusScale[1];
            headConstants(fc, focusHead, s.focusTan, s.focusVecW, s.focusVecH, s.focusTexW, s.focusTexH, s.jitter[2],
                          s.jitter[3]);
            ne.pushFocus = fc;
            std::memcpy(c.focusTan, s.focusTan, sizeof(c.focusTan));
            for (int row = 0; row < 3; ++row) {
                float* dst = row == 0 ? c.rot0 : row == 1 ? c.rot1 : c.rot2;
                dst[0] = s.focusRotation[row * 3], dst[1] = s.focusRotation[row * 3 + 1], dst[2] = s.focusRotation[row * 3 + 2];
            }
            c.focus[0] = 1, c.focus[1] = s.focusFeather;
            c.focus[2] = static_cast<float>(s.focusTexW), c.focus[3] = static_cast<float>(s.focusTexH);
            c.jit[2] = s.jitter[2], c.jit[3] = s.jitter[3];
            if (!forInterp)
                ++w.focusWarped;
        }
        c.cnt[0] = trim_on(warpSettings.trimCounts) ? static_cast<float>(kWarpCountMaskTrimmed) : 0.0f;
        c.cnt[1] = warpSettings.disocclusionBg ? 1.0f : 0.0f;
        w.countEvery = warp_count_every(c.cnt[0] > 0 ? kWarpCountMaskTrimmed : kWarpCountMaskDefault);

        float prevOri[4] = {};
        const bool havePrevOri = forInterp
                                     ? framegen_d3d12_native_hist_orientation(e, prevRealTime, prevOri)
                                     : framegen_d3d12_native_luma_orientation(e, prevRealTime, ne.lumaW, ne.lumaH, prevOri);
        if (havePrevOri) {
            float turn[9];
            warp_turn(prevOri, s.orientation, turn);
            for (int row = 0; row < 3; ++row) {
                float* dst = row == 0 ? c.hrot0 : row == 1 ? c.hrot1 : c.hrot2;
                dst[0] = turn[row * 3], dst[1] = turn[row * 3 + 1], dst[2] = turn[row * 3 + 2];
            }
            c.hist[0] = 1, c.hist[1] = static_cast<float>(ne.lumaW), c.hist[2] = static_cast<float>(ne.lumaH);
            c.hist[3] = kWarpColourMismatch;
            if (!forInterp)
                ++w.checked;
        } else {
            c.hrot0[0] = 1, c.hrot1[1] = 1, c.hrot2[2] = 1;
            c.hist[1] = static_cast<float>(ne.lumaW), c.hist[2] = static_cast<float>(ne.lumaH);
        }
        // The head's motion to the slot (its predicted pose): drawn here, the slot's pose submitted (end_generated).
        if (!forInterp && warpSettings.head && fg.slotPoseValid && e < 2) {
            const XrPosef& p = fg.slotPose[e];
            const float slotQ[4] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
            float rel[9];
            warp_turn(s.orientation, slotQ, rel);
            for (int row = 0; row < 3; ++row) {
                float* dst = row == 0 ? c.hrel0 : row == 1 ? c.hrel1 : c.hrel2;
                dst[0] = rel[row * 3], dst[1] = rel[row * 3 + 1], dst[2] = rel[row * 3 + 2];
            }
            float n[9];
            warp_quat_matrix(s.orientation, n);
            const float d[3] = {p.position.x - s.position[0], p.position.y - s.position[1], p.position.z - s.position[2]};
            for (int row = 0; row < 3; ++row)
                c.head[row] = n[0 * 3 + row] * d[0] + n[1 * 3 + row] * d[1] + n[2 * 3 + row] * d[2];
            c.head[3] = 1;
            const float trace = rel[0] + rel[4] + rel[8];
            const double turnDeg = std::acos(std::clamp((trace - 1.0) / 2.0, -1.0, 1.0)) * 57.29577951308232;
            const double moveMm =
                1000.0 * std::sqrt(static_cast<double>(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
            fg.current.turnDeg = std::max(fg.current.turnDeg, static_cast<float>(turnDeg));
            fg.current.moveMm = std::max(fg.current.moveMm, static_cast<float>(moveMm));
            fg.headTurnSum += turnDeg;
            fg.headTurnMax = std::max(fg.headTurnMax, turnDeg);
            fg.headMoveSum += moveMm;
            ++fg.headSlots;
        }
        s.headed = c.head[3] > 0;
        c.ui[1] = (!forInterp && fg.cover) ? 1.0f : 0.0f;
        if (ne.reactive || ne.focusReactive) {
            c.react[0] = ne.reactive ? 1.0f : 0.0f;
            c.react[1] = ne.focusReactive ? 1.0f : 0.0f;
            c.react[2] = warpSettings.reactiveThreshold;
            c.react[3] = static_cast<float>(reactive_bits());
            c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
            if (!forInterp) {
                ++w.reactiveEyes;
                w.focusReactiveEyes += ne.focusReactive ? 1 : 0;
            }
        }
        const bool outerGlass = ne.glassOpaque && ne.glassComposed;
        const bool focusGlass = ne.focusGlassOpaque && ne.focusGlassComposed;
        if (outerGlass || focusGlass) {
            c.glass[0] = outerGlass ? 1.0f : 0.0f;
            c.glass[1] = focusGlass ? 1.0f : 0.0f;
            c.glass[2] = warpSettings.glassThreshold;
            c.glass[3] = static_cast<float>(warp_glass_mode_run(warpSettings.glassMode));
            c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
            if (!forInterp) {
                ++w.glassEyes;
                w.focusGlassEyes += focusGlass ? 1 : 0;
            }
        }
        ne.warp = c;
        eyes.push_back(ne);
    }
    return !eyes.empty();
}

// Native D3D12 warp path (dedicated DIRECT queue, no D3D11On12): builds NativeD3D12WarpEye per eye and executes the
// slot through framegen_d3d12_native_warp_slot (or presents the held real frame N in Picture Perfect / Interpolate).
void copy_kept_native_d3d12() {
    KeptFrame& k = fg.kept;
    if (k.sources.empty())
        return;
    const int64_t t0 = fg_qpc_ns();
    // Picture Perfect (Interpolate): if real frame N was held when N-0.5 was submitted on the real slot, present real N
    // on this intermediate slot via a fast CopyResource (~0.1 ms GPU). On a late-frame cover, fall through to extrapolate.
    if (warpSettings.mode == FramegenMode::Interpolate && k.interpHeld && !fg.cover) {
        const XrSwapchain outChain = k.sources[0].original.swapchain;
        double slotGpuMs = -1.0;
        int outIndex = -1;
        if (framegen_d3d12_native_present_held(outChain, slotGpuMs, outIndex)) {
            k.interpHeld = false;
            for (KeptFrame::Source& s : k.sources) {
                if (s.original.swapchain == outChain) {
                    const XrRect2Di& r = s.original.imageRect;
                    auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(
                        const_cast<XrCompositionLayerBaseHeader*>(k.layers[s.layer]));
                    XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s.view].subImage;
                    sub.imageRect = {r.offset, {s.dstW, s.dstH}};
                    s.inPlace = true;
                    ++fg.current.eyes;
                    fg.current.genIndex = outIndex;
                }
            }
            if (slotGpuMs >= 0.0) {
                fg.gpu.lastMs = slotGpuMs;
                fg.gpu.sumMs += slotGpuMs;
                ++fg.gpu.count;
            }
            fg.copyNs += fg_qpc_ns() - t0;
            ++fg.copySlots;
            return;
        }
        k.interpHeld = false;
    }
    std::vector<KeptFrame::Source*> inPlace;
    XrSwapchain outChain = XR_NULL_HANDLE;
    std::vector<NativeD3D12WarpEye> eyes;
    if (!build_native_d3d12_eyes(k, fg.realTime, fg.previousRealTime, fg.fraction, false, inPlace, outChain, eyes))
        return;
    WarpPass& w = fg.warp;

    std::vector<uint32_t> counts(kWarpCountsTotal, 0);
    bool countsReady = false;
    uint64_t countsSeqOut = 0;
    double slotGpuMs = -1.0;
    int outIndex = -1, frameIndex = -1;
    if (framegen_d3d12_native_warp_slot(outChain, eyes.data(), eyes.size(), counts.data(), fg.ringCount, countsReady,
                                        countsSeqOut, slotGpuMs, outIndex, frameIndex)) {
        for (size_t i = 0; i < inPlace.size(); ++i) {
            KeptFrame::Source* s = inPlace[i];
            const XrRect2Di& r = s->original.imageRect;
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
            XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
            sub.imageRect = {r.offset, {s->dstW, s->dstH}};
            s->inPlace = true;
            ++w.warped;
            ++w.inPlace;
            ++fg.current.eyes;
            fg.current.genIndex = outIndex;
            fg.current.frameIndex = frameIndex;
            fg.current.focusOwn += s->focusMotion12 ? 1 : 0;
            fg.current.reactive += (eyes[i].warp.react[0] > 0 || eyes[i].warp.react[1] > 0 ||
                                    eyes[i].warp.glass[0] > 0 || eyes[i].warp.glass[1] > 0)
                                       ? 1
                                       : 0;
            fg.current.colourCheck += eyes[i].warp.hist[0] > 0 ? 1 : 0;
            fg.current.headed += s->headed ? 1 : 0;
        }
        if (countsReady) {
            const uint32_t* u = counts.data();
            w.sampled += u[0];
            w.suppressed += u[1];
            w.moved += u[2];
            w.edges += u[3];
            w.held += u[4];
            w.uiHeld += u[5];
            w.focusEdges += u[10];
            w.focusSampled += u[11];
            w.reactiveHeld += u[12];
            w.focusReactiveHeld += u[13];
            w.maskCounted[0] += u[14];
            w.maskCounted[1] += u[15];
            for (unsigned g = 0; g < 8; ++g)
                w.glass[g] += u[kWarpGlassOffset + g];
            if (u[14] || u[15])
                for (int b = 0; b < 2; ++b)
                    for (int v = 1; v < 256; ++v)
                        w.maskHist[b][v] += u[kWarpHistogramOffset + b * 256 + v];
            if (fg.ringCount - countsSeqOut < static_cast<uint64_t>(Framegen::kRing)) {
                Framegen::SlotRecord& r = fg.ring[countsSeqOut % Framegen::kRing];
                r.sampled = u[0];
                r.changedOuter = u[6];
                r.changedFocus = u[7];
                r.genSum = u[8];
                r.frameSum = u[9];
            }
        }
        if (slotGpuMs >= 0.0) {
            fg.gpu.lastMs = slotGpuMs;
            fg.gpu.sumMs += slotGpuMs;
            ++fg.gpu.count;
        }
    } else {
        for (KeptFrame::Source* s : inPlace)
            s->headed = false;
        framegen_d3d12_skipped(nullptr, inPlace.size());
    }
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
