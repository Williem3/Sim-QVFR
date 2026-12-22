// The paced frame generator: the copy of a frame's layers and what its generated frames are made from, taken in the
// game's xrEndFrame: the composed eyes (v4d3d11_composed_eyes) and the views' motion vectors and depth from the game's
// mod (games/adapter.h framegen_view).
//
// Ported from Sim-QVFR (layer/framegen.cpp) and AMS2 QVFR (src/proxy/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

#include "layer/framegen_paced/state.h"
#include "layer/layer.h"

namespace simqvfr::layer::framegen_paced {

using Microsoft::WRL::ComPtr;

static_assert(offsetof(XrCompositionLayerProjection, space) == offsetof(XrCompositionLayerBaseHeader, space) &&
                  offsetof(XrCompositionLayerQuad, space) == offsetof(XrCompositionLayerBaseHeader, space) &&
                  offsetof(XrCompositionLayerCylinderKHR, space) == offsetof(XrCompositionLayerBaseHeader, space) &&
                  offsetof(XrCompositionLayerEquirect2KHR, space) == offsetof(XrCompositionLayerBaseHeader, space),
              "every layer type kept has its space where the header has it");

namespace {

constexpr float kRecentreM = 0.5f;  // a head that moved this far in a frame: the tracking space changed

// The layer's own structure into `to`. False: a type that is not kept.
bool copy_layer(const XrCompositionLayerBaseHeader& from, Kept::Layer& to) {
    switch (from.type) {
        case XR_TYPE_COMPOSITION_LAYER_PROJECTION:
            to.projection = reinterpret_cast<const XrCompositionLayerProjection&>(from);
            to.views.assign(to.projection.views, to.projection.views + to.projection.viewCount);
            for (auto& v : to.views) v.next = nullptr;
            to.projection.views = to.views.data();
            return true;
        case XR_TYPE_COMPOSITION_LAYER_QUAD:
            to.quad = reinterpret_cast<const XrCompositionLayerQuad&>(from);
            return true;
        case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR:
            to.cylinder = reinterpret_cast<const XrCompositionLayerCylinderKHR&>(from);
            return true;
        case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR:
            to.equirect = reinterpret_cast<const XrCompositionLayerEquirect2KHR&>(from);
            return true;
        default:
            return false;
    }
}

// The texture of `from` copied to our device: the game's next frame draws over it.
bool copy_texture(Session& s, ID3D11ShaderResourceView* from, uint32_t w, uint32_t h, Texture& to) {
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    from->GetDesc(&view);
    ComPtr<ID3D11Resource> source;
    ComPtr<ID3D11Texture2D> texture;
    from->GetResource(&source);
    if (FAILED(source.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    if (d.Width < w || d.Height < h || d.SampleDesc.Count != 1) return false;
    if ((!to.game || to.w != w || to.h != h || to.format != view.Format) &&
        !s.dev.make(w, h, 1, view.Format, false, to))
        return false;
    UINT slice = 0, mip = 0;
    if (view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) mip = view.Texture2D.MostDetailedMip;
    if (view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY)
        slice = view.Texture2DArray.FirstArraySlice, mip = view.Texture2DArray.MostDetailedMip;
    const D3D11_BOX box{0, 0, 0, w, h, 1};
    s.dev.game_waits(to.read);
    s.dev.game_context()->CopySubresourceRegion(to.game.Get(), 0, 0, 0, 0, texture.Get(),
                                                D3D11CalcSubresource(mip, slice, d.MipLevels),
                                                d.Width == w && d.Height == h ? nullptr : &box);
    return true;
}

// A view's vectors and depth for the warp.
bool copy_view(Session& s, int slot, int view, const games::FramegenView& from, warp::ViewSource& to) {
    Texture &motion = s.views[slot].motion[view], &depth = s.views[slot].depth[view];
    if (!from.motion || !from.depth || !copy_texture(s, from.motion, from.width, from.height, motion) ||
        !copy_texture(s, from.depth, from.width, from.height, depth)) {
        if (!std::exchange(g.formatLogged, true))
            logf(
                "framegen paced: view %d's vectors or depth (%u x %u) can't be copied to another device: no generated "
                "frames from them",
                view, from.width, from.height);
        return false;
    }
    to.motion = motion.srv;
    to.depth = depth.srv;
    to.w = from.width;
    to.h = from.height;
    to.unit[0] = from.viewWidth ? (float)from.width / (float)from.viewWidth : 1.0f;
    to.unit[1] = from.viewHeight ? (float)from.height / (float)from.viewHeight : 1.0f;
    for (int i = 0; i < 2; ++i) {
        to.depthTerms[i] = (float)from.depthTerms[i];
        to.jitter[i] = from.jitter[i];
    }
    to.headInVectors = !from.headRemoved;
    return true;
}

// The eye's image in the frame's swapchains: its index in `out.uses`, -1 where the warp can't draw it.
int eye_use(const XrSwapchainSubImage& image, const Frame& out) {
    const XrRect2Di& r = image.imageRect;
    for (size_t i = 0; i < out.uses.size(); ++i) {
        const Chain& c = *out.uses[i].chain;
        if (c.h != image.swapchain) continue;
        const bool fits = r.offset.x >= 0 && r.offset.y >= 0 && r.extent.width > 0 && r.extent.height > 0 &&
                          (uint32_t)(r.offset.x + r.extent.width) <= c.width &&
                          (uint32_t)(r.offset.y + r.extent.height) <= c.height && image.imageArrayIndex < c.slices;
        if (fits) return (int)i;
    }
    if (!std::exchange(g.misfitLogged, true))
        logf(
            "framegen paced: the composed eye (%d x %d from (%d, %d), slice %u) does not fit its swapchain: no "
            "generated frames",
            r.extent.width, r.extent.height, r.offset.x, r.offset.y, image.imageArrayIndex);
    return -1;
}

EyeRecord record_of(const XrCompositionLayerProjectionView& v, XrSpace space, const ComposedEyes& eyes, int e,
                    XrTime time) {
    EyeRecord now;
    now.time = time;
    now.space = space;
    const XrQuaternionf& q = v.pose.orientation;
    const XrVector3f& p = v.pose.position;
    now.pose = {{q.x, q.y, q.z, q.w}, {p.x, p.y, p.z}};
    now.focus = eyes.focus;
    std::memcpy(now.outerTan, eyes.outerTan[e], sizeof(now.outerTan));
    if (eyes.focus) {
        std::memcpy(now.focusTan, eyes.focusTan[e], sizeof(now.focusTan));
        std::memcpy(now.focusTurn, eyes.rotation[e], sizeof(now.focusTurn));
    }
    return now;
}

// One eye of the game's frame: the composed image, the views' vectors, this frame's pose and the one before's.
Input take_eye(Session& s, int e, const XrCompositionLayerProjection& layer, const ComposedEyes& eyes, Frame& out) {
    const XrCompositionLayerProjectionView& v = layer.views[e];
    const int use = eye_use(v.subImage, out);
    if (use < 0) return Input::NoImage;
    const EyeRecord now = record_of(v, layer.space, eyes, e, out.at.time);
    const EyeRecord before = std::exchange(g.record[e], now);

    games::FramegenView outer, focus;
    if (!game->framegen_view(e, outer) || !outer.fresh || !outer.width || !outer.height) return Input::NoVectors;
    if (!before.time || before.time != g.realTime || before.space != now.space) return Input::Skip;
    const float d[3] = {now.pose.p[0] - before.pose.p[0], now.pose.p[1] - before.pose.p[1],
                        now.pose.p[2] - before.pose.p[2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > kRecentreM * kRecentreM) return Input::Skip;
    if (out.views < 0) return Input::Skip;

    warp::EyeSource& to = out.eye[e];
    const XrRect2Di& r = v.subImage.imageRect;
    out.eyeUse[e] = use;
    to.colour = out.uses[use].chain->images[out.uses[use].image].tex.ours;
    to.x = (uint32_t)r.offset.x;
    to.y = (uint32_t)r.offset.y;
    to.slice = v.subImage.imageArrayIndex;
    to.w = (uint32_t)r.extent.width;
    to.h = (uint32_t)r.extent.height;
    to.tan[0] = std::tan(v.fov.angleLeft);
    to.tan[1] = std::tan(v.fov.angleRight);
    to.tan[2] = std::tan(v.fov.angleUp);
    to.tan[3] = std::tan(v.fov.angleDown);
    to.pose = now.pose;
    to.before = before.pose;
    to.time = now.time;
    to.beforeTime = before.time;
    std::memcpy(to.outer.tan, now.outerTan, sizeof(to.outer.tan));
    std::memcpy(to.outer.prevTan, before.outerTan, sizeof(to.outer.prevTan));
    if (!copy_view(s, out.views, e, outer, to.outer)) return Input::Skip;
    to.hasFocus = now.focus && before.focus && game->framegen_view(2 + e, focus) && focus.fresh && focus.width &&
                  focus.height && copy_view(s, out.views, 2 + e, focus, to.focus);
    std::memcpy(to.focus.tan, now.focusTan, sizeof(to.focus.tan));
    std::memcpy(to.focus.prevTan, before.focusTan, sizeof(to.focus.prevTan));
    std::memcpy(to.focus.turn, now.focusTurn, sizeof(to.focus.turn));
    std::memcpy(to.focus.prevTurn, before.focusTurn, sizeof(to.focus.prevTurn));
    to.feather = eyes.feather;
    return Input::Ready;
}

// The layer with the composed eyes, -1 without.
int composed_layer(const Kept& kept, ComposedEyes& eyes) {
    for (int i = 0; i < (int)kept.layers.size(); ++i) {
        const auto& v = kept.layers[i].views;
        if (v.size() == 2 && v[0].subImage.swapchain == v[1].subImage.swapchain &&
            v4d3d11_composed_eyes(v[0].subImage.swapchain, eyes))
            return i;
    }
    return -1;
}

}  // namespace

bool Kept::copy(const XrFrameEndInfo& from) {
    info = from;
    info.next = nullptr;
    layers.clear();
    layers.reserve(from.layerCount);
    headers.clear();
    bool all = true;
    for (uint32_t i = 0; i < from.layerCount; ++i) {
        const XrCompositionLayerBaseHeader* src = from.layers[i];
        Layer& l = layers.emplace_back();
        if (!src || !copy_layer(*src, l)) {
            layers.pop_back();
            all = false;
            continue;
        }
        l.header.next = nullptr;
        for (auto* n = static_cast<const XrBaseInStructure*>(src->next); n; n = n->next)
            if (n->type == XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR) {
                l.scaleBias = *reinterpret_cast<const XrCompositionLayerColorScaleBiasKHR*>(n);
                l.scaleBias.next = nullptr;
                l.header.next = &l.scaleBias;
            }
        headers.push_back(&l.header);
    }
    info.layerCount = (uint32_t)headers.size();
    info.layers = headers.data();
    return all;
}

void take_picture(Session& s, Frame& out) {
    Input input = Input::NoImage;
    ComposedEyes eyes;
    if (const int layer = game ? composed_layer(out.kept, eyes) : -1; layer >= 0) {
        out.layer = layer;
        const XrCompositionLayerProjection& l = out.kept.layers[layer].projection;
        const Input eye[2] = {take_eye(s, 0, l, eyes, out), take_eye(s, 1, l, eyes, out)};
        input = std::max(eye[0], eye[1]);
    }
    if (input == Input::Ready) {
        out.moves = g.armed;
        g.missingRow = 0;
        if (++g.readyRow >= kReadyFrames) g.ready = true;
        return;
    }
    if (input == Input::Skip) return;
    g.readyRow = 0;
    g.missing = input;
    if (++g.missingRow >= kMissingFrames) g.ready = false;
}

}  // namespace simqvfr::layer::framegen_paced
