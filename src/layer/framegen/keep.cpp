// Frame generation's kept frame (layer/framegen/state.h): what the game's xrEndFrame submitted deep-copied with each
// composed eye's warp inputs (framegen_keep), the session's device, and the layer's own swapchains per format.
#include "layer/framegen/state.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

#include "games/adapter.h"
#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

namespace {

size_t layer_size(XrStructureType type) {
    switch (type) {
    case XR_TYPE_COMPOSITION_LAYER_PROJECTION: return sizeof(XrCompositionLayerProjection);
    case XR_TYPE_COMPOSITION_LAYER_QUAD: return sizeof(XrCompositionLayerQuad);
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: return sizeof(XrCompositionLayerCylinderKHR);
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR: return sizeof(XrCompositionLayerCubeKHR);
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR: return sizeof(XrCompositionLayerEquirect2KHR);
    default: return 0;
    }
}

static_assert(offsetof(XrCompositionLayerProjection, space) == offsetof(XrCompositionLayerQuad, space) &&
                  offsetof(XrCompositionLayerCylinderKHR, space) == offsetof(XrCompositionLayerQuad, space) &&
                  offsetof(XrCompositionLayerCubeKHR, space) == offsetof(XrCompositionLayerQuad, space) &&
                  offsetof(XrCompositionLayerEquirect2KHR, space) == offsetof(XrCompositionLayerQuad, space),
              "every layer type copied keeps its space at one offset");

// The swapchains a non-projection layer shows (for dropping the kept frame when one of them goes).
void layer_chains(const XrCompositionLayerBaseHeader* layer, std::vector<XrSwapchain>& out) {
    switch (layer->type) {
    case XR_TYPE_COMPOSITION_LAYER_QUAD:
        out.push_back(reinterpret_cast<const XrCompositionLayerQuad*>(layer)->subImage.swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer)->subImage.swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerCubeKHR*>(layer)->swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerEquirect2KHR*>(layer)->subImage.swapchain);
        break;
    default: break;
    }
}

// The head's own motion between the real frame before and this one for eye `v` (its view `view`, composed as `eyes`):
// from the frame before's record (kept when it was submitted, `displayTime` then), which this frame's replaces. False:
// no record of the frame before (the first frame, or one that failed between).
bool head_motion(const XrCompositionLayerProjectionView& view, uint32_t v, const ComposedEyes& eyes, XrTime displayTime,
                 Framegen::EyeRecord& before) {
    Framegen::EyeRecord& r = fg.eyeRecord[v];
    const bool known = r.time > 0 && r.time == fg.realTime;  // the vectors' span: the last real frame the runtime took
    before = r;
    r = Framegen::EyeRecord{};
    r.time = displayTime;
    r.orientation[0] = view.pose.orientation.x, r.orientation[1] = view.pose.orientation.y;
    r.orientation[2] = view.pose.orientation.z, r.orientation[3] = view.pose.orientation.w;
    r.position[0] = view.pose.position.x, r.position[1] = view.pose.position.y, r.position[2] = view.pose.position.z;
    std::memcpy(r.outerTan, eyes.outerTan[v], sizeof(r.outerTan));
    r.focus = eyes.focus;
    std::memcpy(r.focusTan, eyes.focusTan[v], sizeof(r.focusTan));
    std::memcpy(r.focusRotation, eyes.rotation[v], sizeof(r.focusRotation));
    return known;
}

// The head's motion for one view of eye record `now` against `before` (the focus view's: `focus`).
WarpHead head_of(const Framegen::EyeRecord& now, const Framegen::EyeRecord& before, bool focus) {
    float mc[9], mp[9];
    warp_view_frame(now.orientation, focus ? now.focusRotation : nullptr, mc);
    warp_view_frame(before.orientation, focus ? before.focusRotation : nullptr, mp);
    return warp_head(mc, now.position, mp, before.position, focus ? before.focusTan : before.outerTan);
}

// A composed eye of this frame with this frame's vectors: its extrapolation's inputs (Source::warp). Else copied.
void warp_source(const XrCompositionLayerProjectionView& view, uint32_t v, KeptFrame::Source& s, XrTime displayTime) {
    if (warpSettings.mode == FramegenMode::Copy || v > 1)
        return;
    ComposedEyes eyes;
    games::FramegenView fv;  // the game's mod's (adapter.h framegen_view)
    const bool native12 = framegen_d3d12_native_active();
    // A D3D12 game's, wrapped (framegen_d3d12.h): its vectors, depth and reactive mask (D3D11On12 path only).
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion12, depth12, reactive12, glassOpaque12, glassComposed12;
    if (!game ||
        !(v4d3d11_composed_eyes(view.subImage.swapchain, eyes) || framegen_d3d12_composed_eyes(view.subImage.swapchain, eyes)) ||
        !game->framegen_view(static_cast<int>(v), fv) || !fv.fresh || !fv.width || !fv.height ||
        (native12 && !fv.motion12) ||
        (!native12 && fv.motion12 &&
         !framegen_d3d12_inputs(static_cast<int>(v), fv, motion12, depth12, &reactive12, &glassOpaque12, &glassComposed12))) {
        if (game && v < 2) {  // the eye's pose kept whatever the vectors (the next frame's frame before)
            ComposedEyes composed;
            Framegen::EyeRecord unused;
            if (v4d3d11_composed_eyes(view.subImage.swapchain, composed) ||
                framegen_d3d12_composed_eyes(view.subImage.swapchain, composed))
                head_motion(view, v, composed, displayTime, unused);
        }
        return;
    }
    Framegen::EyeRecord before;
    const bool beforeKnown = head_motion(view, v, eyes, displayTime, before);
    const Framegen::EyeRecord& now = fg.eyeRecord[v];
    const auto& outer = eyes.outerTan;
    WarpGeometry& g = s.geometry;
    fov_tangents_of(view.fov, g.outTan);
    std::memcpy(g.outerTan, outer[v], sizeof(g.outerTan));
    g.outW = static_cast<float>(view.subImage.imageRect.extent.width);
    g.outH = static_cast<float>(view.subImage.imageRect.extent.height);
    g.vecW = static_cast<float>(fv.viewWidth ? fv.viewWidth : fv.width);    // the vectors' pixels
    g.vecH = static_cast<float>(fv.viewHeight ? fv.viewHeight : fv.height);
    s.texW = fv.width;
    s.texH = fv.height;
    {  // drawn at the native eye's size at most: the output's density above it isn't the warp's to keep
        uint32_t nativeW, nativeH;
        {
            std::lock_guard guard(quad.mutex);
            nativeW = quad.nativeW;
            nativeH = quad.nativeH;
        }
        const XrExtent2Di e = view.subImage.imageRect.extent;
        s.dstW = nativeW ? std::min(e.width, static_cast<int32_t>(nativeW)) : e.width;
        s.dstH = nativeH ? std::min(e.height, static_cast<int32_t>(nativeH)) : e.height;
    }
    if (!(g.outTan[1] > g.outTan[0]) || !(g.outTan[2] > g.outTan[3]) || !(g.outerTan[1] > g.outerTan[0]) ||
        !(g.outerTan[2] > g.outerTan[3]))
        return;
    s.motion = fv.motion;
    s.depth = fv.depth;
    s.reactive = fv.reactive;
    if (native12) {
        s.motion12 = fv.motion12;
        s.depth12 = fv.depth12;
        s.motionState = fv.motionState;
        s.depthState = fv.depthState;
        s.reactive12 = fv.reactive12;
        s.reactiveState = fv.reactiveState;
        s.glassOpaque12 = fv.glassOpaque12;
        s.glassComposed12 = fv.glassComposed12;
        s.glassState = fv.glassState;
    }
    if (fv.reactive || (native12 && fv.reactive12)) {  // the mod's default bits with its mask (said once it changes)
        if (const int was = modReactiveBits.exchange(fv.reactiveBits, std::memory_order_relaxed); was != fv.reactiveBits)
            logf("framegen: the game's mod's reactive mask default: %d (0x%02x; 0 none said, -1 the threshold); frame N's "
                 "own pixel %s",
                 fv.reactiveBits, fv.reactiveBits > 0 ? fv.reactiveBits : 0, reactive_mode_text().c_str());
    }
    if (fv.glassOpaque && fv.glassComposed) {
        s.glassOpaque = fv.glassOpaque;
        s.glassComposed = fv.glassComposed;
    }
    s.depthTerms[0] = static_cast<float>(fv.depthTerms[0]);
    s.depthTerms[1] = static_cast<float>(fv.depthTerms[1]);
    s.depthReversed = fv.depthTerms[1] > 0;  // depth = t0 + t1 / distance: falls with distance (1 near) where t1 > 0
    if (!fv.headRemoved) {  // the game's vectors carry the head's own motion: taken out before the push
        if (beforeKnown) {
            s.head = head_of(now, before, false);
            s.headSwapped = head_of(before, now, false);
        }
        ++(beforeKnown ? fg.warp.headTakenOut : fg.warp.headLeftIn);
        if (!fg.headLogged) {
            fg.headLogged = true;
            log_line("framegen: the game's vectors carry the head's own motion (its mod says so): the warp takes a "
                     "head-only reprojection out of them (the turn everywhere, the move by each texel's depth), from the "
                     "two real frames' eye poses and tangents");
        }
    }
    s.jitter[0] = fv.jitter[0];
    s.jitter[1] = fv.jitter[1];
    s.frameTimeMs = fv.frameTimeMs;
    s.orientation[0] = view.pose.orientation.x, s.orientation[1] = view.pose.orientation.y;
    s.orientation[2] = view.pose.orientation.z, s.orientation[3] = view.pose.orientation.w;
    s.position[0] = view.pose.position.x, s.position[1] = view.pose.position.y, s.position[2] = view.pose.position.z;
    if (eyes.uiMask) {
        s.uiMask = eyes.uiMask;
        std::memcpy(s.uiOuter, eyes.outerSource[v], sizeof(s.uiOuter));
        std::memcpy(s.uiFocus, eyes.focusSource[v], sizeof(s.uiFocus));
    }
    s.warp = true;
    // The focus view's own vectors (DLSS's focus slot, or vectors only's), this frame's, with its box in the output.
    games::FramegenView ff;
    const float(&ft)[4] = eyes.focusTan[v];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> focusMotion12, focusDepth12, focusReactive12, focusGlassOpaque12,
        focusGlassComposed12;
    if (eyes.focus && game->framegen_view(2 + static_cast<int>(v), ff) && ff.fresh && ff.width && ff.height &&
        ft[1] > ft[0] && ft[2] > ft[3] &&
        (!native12 || ff.motion12) &&
        (native12 || !ff.motion12 ||
         framegen_d3d12_inputs(2 + static_cast<int>(v), ff, focusMotion12, focusDepth12, &focusReactive12,
                               &focusGlassOpaque12, &focusGlassComposed12))) {
        const float fw = static_cast<float>(ff.viewWidth ? ff.viewWidth : ff.width);
        const float fh = static_cast<float>(ff.viewHeight ? ff.viewHeight : ff.height);
        // Its pixels' tangents (in its own frame; its turn against the eye is small) over the output's pixels'.
        s.focusScale[0] = ((ft[1] - ft[0]) / fw) * (g.outW / (g.outTan[1] - g.outTan[0]));
        s.focusScale[1] = ((ft[2] - ft[3]) / fh) * (g.outH / (g.outTan[2] - g.outTan[3]));
        std::memcpy(s.focusTan, ft, sizeof(s.focusTan));
        std::memcpy(s.focusRotation, eyes.rotation[v], sizeof(s.focusRotation));
        s.focusFeather = eyes.feather;
        s.focusMotion = ff.motion;
        s.focusDepth = ff.depth;
        s.focusReactive = ff.reactive;  // (none: the outer view's mask read in the box)
        if (native12) {
            s.focusMotion12 = ff.motion12;
            s.focusDepth12 = ff.depth12;
            s.focusMotionState = ff.motionState;
            s.focusDepthState = ff.depthState;
            s.focusReactive12 = ff.reactive12;
            s.focusReactiveState = ff.reactiveState;
            s.focusGlassOpaque12 = ff.glassOpaque12;
            s.focusGlassComposed12 = ff.glassComposed12;
            s.focusGlassState = ff.glassState;
        }
        if (ff.glassOpaque && ff.glassComposed) {  // (none: the outer view's glass inputs read in the box)
            s.focusGlassOpaque = ff.glassOpaque;
            s.focusGlassComposed = ff.glassComposed;
        }
        s.focusTexW = ff.width;
        s.focusTexH = ff.height;
        s.focusVecW = fw;
        s.focusVecH = fh;
        if (!ff.headRemoved && beforeKnown && before.focus) {
            s.focusHead = head_of(now, before, true);
            s.focusHeadSwapped = head_of(before, now, true);
        }
        s.jitter[2] = ff.jitter[0];
        s.jitter[3] = ff.jitter[1];
    }
}

// `info` deep-copied into `k`; false: a layer of a type it can't copy (the frame isn't shown again).
bool deep_copy(const XrFrameEndInfo* info, KeptFrame& k) {
    k = KeptFrame{};
    k.info = *info;
    k.info.next = nullptr;
    k.views.reserve(info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        const size_t size = layer ? layer_size(layer->type) : 0;
        if (!size)
            return false;
        auto bytes = std::make_unique<std::byte[]>(size);
        std::memcpy(bytes.get(), layer, size);
        auto* copy = reinterpret_cast<XrCompositionLayerBaseHeader*>(bytes.get());
        copy->next = nullptr;  // chained structures (depth, settings) describe the real frame; not carried
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(copy);
            auto& views = k.views.emplace_back(proj->views, proj->views + proj->viewCount);
            for (uint32_t v = 0; v < proj->viewCount; ++v) {
                views[v].next = nullptr;
                k.chains.push_back(views[v].subImage.swapchain);
                KeptFrame::Source s;
                s.layer = i;
                s.view = v;
                s.original = views[v].subImage;
                ID3D11Texture2D* image = nullptr;
                ID3D12Resource* image12 = nullptr;
                if (framegen_d3d12_native_active()) {
                    if (framegen_d3d12_submitted_image12(views[v].subImage.swapchain, &image12, &s.format) && image12) {
                        s.image12 = image12;
                        warp_source(views[v], v, s, info->displayTime);
                        k.sources.push_back(std::move(s));
                    }
                } else if ((v4d3d11_submitted_image(views[v].subImage.swapchain, &image, &s.format) ||
                            framegen_d3d12_submitted_image(views[v].subImage.swapchain, &image, &s.format)) &&
                           image) {
                    s.image = image;
                    warp_source(views[v], v, s, info->displayTime);
                    k.sources.push_back(std::move(s));
                }
            }
            proj->views = views.data();
        } else {
            layer_chains(copy, k.chains);
        }
        // Every composition layer type here has its space right after the base header's fields.
        k.spaces.push_back(reinterpret_cast<const XrCompositionLayerQuad*>(copy)->space);
        k.layers.push_back(copy);
        k.storage.push_back(std::move(bytes));
    }
    k.info.layers = k.layers.data();
    k.info.layerCount = static_cast<uint32_t>(k.layers.size());
    return true;
}

}  // namespace

// The device the warp draws on: the session's D3D11 device, or on a D3D12 session the D3D11On12 one
// (framegen_d3d12.h; sessionGraphics.d3d11 stays null there).
ID3D11Device* session_device() {
    if (ID3D11Device* on12 = framegen_d3d12_device())
        return on12;
    std::lock_guard guard(quad.mutex);
    return sessionGraphics.d3d11;
}

// The layer's own chain for `format`, at least `w` x `h`: made at exactly the views' size, made again when they
// outgrow it, and smaller when they have needed less than 60% of it for kShrinkSlots slots in a row (not at every
// live resolution step: each chain is the size of the composed eyes). The old one retired.
constexpr int kShrinkSlots = 900;
OwnChain* own_chain(XrSession session, int64_t format, uint32_t w, uint32_t h) {
    OwnChain* c = nullptr;
    for (OwnChain& o : fg.own)
        if (o.format == format)
            c = &o;
    const bool fits = c && c->chain && c->width >= w && c->height >= h;
    if (fits) {
        const bool undersized = static_cast<uint64_t>(w) * h * 10 < static_cast<uint64_t>(c->width) * c->height * 6;
        c->smallSlots = undersized ? c->smallSlots + 1 : 0;
        if (c->smallSlots < kShrinkSlots || c->pending.acquired)
            return c;
    }
    if (c && c->pending.acquired)
        return nullptr;  // a timed-out image of the old chain still out
    const uint32_t width = w, height = h;
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                      XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = format;
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = width;
    info.height = height;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("framegen: its swapchain %ux%u (format %lld) failed (%d); the slots between show the real frame's own images",
             width, height, static_cast<long long>(format), r);
        if (chain)
            next.DestroySwapchain(chain);
        if (fits)
            c->smallSlots = 0;  // the larger one kept
        return fits ? c : nullptr;
    }
    if (!c)
        c = &fg.own.emplace_back();
    if (c->chain)
        fg.retired.push_back({c->chain, 8});  // the runtime may still read its last image for a few frames
    c->format = format;
    c->chain = chain;
    c->width = width;
    c->height = height;
    c->pending = {};
    c->smallSlots = 0;
    c->images.clear();
    for (const auto& image : images)
        c->images.push_back(image.texture);
    logf("framegen: swapchain %p %ux%u (%u images, format %lld, ~%.0f MB at 4 bytes a pixel) for the slots between",
         static_cast<void*>(chain), width, height, count, static_cast<long long>(format),
         4.0 * width * height * count / (1024.0 * 1024.0));
    return c;
}

}  // namespace framegen_impl

// The entry points (layer/layer.h) were outside the single file's anonymous namespace and used its parts as before.
using namespace framegen_impl;

bool framegen_keep(const XrFrameEndInfo* submitted) {
    if (!experiment.framegen)
        return false;
    std::lock_guard guard(fg.mutex);
    fg.candidateReady = deep_copy(submitted, fg.candidate);
    if (fg.candidateReady) {
        framegen_d3d12_mark_kept();
        // Picture Perfect (Interpolate): copy real frame N into the 2-slot native D3D12 history ring and, when armed
        // with N-1 in history, render midpoint N-0.5 into the next output image so next.EndFrame presents N-0.5 while
        // real N is held for the intermediate slot.
        if (warpSettings.mode == FramegenMode::Interpolate && submitted) {
            if (framegen_d3d12_native_active()) {
                if (!fg.armed) {
                    framegen_d3d12_native_interp_reset();
                } else {
                    std::vector<KeptFrame::Source*> inPlace;
                    XrSwapchain outChain = XR_NULL_HANDLE;
                    std::vector<NativeD3D12WarpEye> eyes;
                    if (build_native_d3d12_eyes(fg.candidate, submitted->displayTime, fg.realTime, 0.5f, true, inPlace,
                                                outChain, eyes)) {
                        std::vector<uint32_t> counts(kWarpCountsTotal, 0);
                        bool countsReady = false;
                        uint64_t countsSeqOut = 0;
                        double slotGpuMs = -1.0;
                        int outIndex = -1, frameIndex = -1;
                        if (framegen_d3d12_native_interp_present(outChain, eyes.data(), eyes.size(), true, counts.data(),
                                                                 fg.ringCount, countsReady, countsSeqOut, slotGpuMs,
                                                                 outIndex, frameIndex)) {
                            fg.candidate.interpHeld = true;
                            WarpPass& w = fg.warp;
                            w.warped += inPlace.size();
                            w.inPlace += inPlace.size();
                            for (const NativeD3D12WarpEye& ne : eyes) {
                                if (ne.focus)
                                    ++w.focusWarped;
                                if (ne.reactive || ne.focusReactive) {
                                    ++w.reactiveEyes;
                                    w.focusReactiveEyes += ne.focusReactive ? 1 : 0;
                                }
                                if ((ne.glassOpaque && ne.glassComposed) || (ne.focusGlassOpaque && ne.focusGlassComposed)) {
                                    ++w.glassEyes;
                                    w.focusGlassEyes += (ne.focusGlassOpaque && ne.focusGlassComposed) ? 1 : 0;
                                }
                            }
                            if (countsReady) {
                                w.sampled += counts[0];
                                w.suppressed += counts[1];
                                w.moved += counts[2];
                                w.edges += counts[3];
                            }
                            if (slotGpuMs >= 0.0) {
                                fg.gpu.lastMs = slotGpuMs;
                                fg.gpu.sumMs += slotGpuMs;
                                ++fg.gpu.count;
                            }
                        }
                    }
                }
            } else if (!framegen_d3d12_active()) {
                if (!fg.armed) {
                    d3d11_interp_reset();
                } else if (d3d11_interp_present(fg.candidate, submitted->displayTime)) {
                    fg.candidate.interpHeld = true;
                }
            }
        }
    }
    return fg.candidateReady;
}

}  // namespace simqvfr::layer
