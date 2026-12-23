// Assetto Corsa's mod: W0's view of the game's copies and resolves around widened textures. Built with the SDK alone.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_w0_internal.h"

namespace acmod {

using namespace w0_impl;

namespace {

constexpr uint32_t kCopySaidMax = 32;  // distinct copy / resolve lines said per session

}  // namespace

// ---- The game's copies and resolves around widened textures ----

CopySide W0::side_of(void* resource) const {
    CopySide s;
    auto* r = static_cast<ID3D11Resource*>(resource);
    if (!r)
        return s;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return s;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
        return s;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);  // a widened texture's asked size (GetDesc answering it): the real one from its record below
    t->Release();
    s.texture = true;
    s.format = d.Format;
    s.samples = d.SampleDesc.Count;
    s.width = s.askedW = d.Width;
    s.height = s.askedH = d.Height;
    s.bind = d.BindFlags;
    s.usage = d.Usage;
    s.layers = d.ArraySize;
    SqvfrTextureWidened w;
    if (sqvfr::texture_widened(host_, resource, w)) {
        s.widened = true;
        s.askedW = w.askedWidth;
        s.askedH = w.askedHeight;
        s.width = w.width;
        s.height = w.height;
    }
    return s;
}

std::string W0::side_text(const CopySide& s) const {
    if (!s.texture)
        return "not a 2D texture";
    return printf_string("%s x%u %ux%u (%s, bind 0x%x%s)", format_name(s.format).c_str(), s.samples, s.width, s.height,
                         s.widened ? "widened" : "as asked", s.bind,
                         s.usage ? printf_string(", usage %u", s.usage).c_str() : "");
}

std::string W0::place_text() const {
    const int e = tracker_.eye();
    if (e < 0)
        return "outside the eyes";
    if (tracker_.phase() == Phase::Post)
        return printf_string("eye %d post", e);
    if (boundKind_ == BindKind::Scene)
        return printf_string("eye %d scene group %u", e, tracker_.group());
    return printf_string("eye %d scene after group %u", e, tracker_.group());
}

void W0::copy_seen(const char* kind, const CopySide& src, const CopySide& dst, CopyPlan plan, bool replacedOk,
                   const std::string& note) {
    const bool touchesWidened = src.widened || dst.widened;
    const char* word = "";
    std::string outcome;
    switch (plan) {
        case CopyPlan::Through:
            word = touchesWidened ? "through" : "through-unwidened";
            outcome = touchesWidened ? "through (sizes match)" : "through (neither widened)";
            break;
        case CopyPlan::ThroughStockFails:
            word = "stock-fails";
            outcome = "through (D3D11 refuses it at any size: " + note + ")";
            break;
        case CopyPlan::Replace:
            word = replacedOk ? "replaced" : "replace-failed";
            outcome = replacedOk ? "REPLACED (" + note + ")"
                                 : "FAILED: W0's own copy couldn't be made (" + note + "): let through, D3D11 drops it";
            break;
        case CopyPlan::Cannot:
            word = "cannot";
            outcome = "CANNOT be copied: " + note + " (let through, D3D11 drops it)";
            break;
        case CopyPlan::Fails:
            word = "fails";
            outcome = "DROPPED by D3D11 (sizes differ; ac_copy_fix 0: let through)";
            break;
    }
    Counts* both[2] = {&counts_, &sinceSummary_};
    for (Counts* c : both) {
        if (!touchesWidened) {
            ++c->gameCopiesUnwidened;
            continue;
        }
        ++c->gameCopies;
        if (plan == CopyPlan::Through)
            ++c->gameCopiesThrough;
        else if (plan == CopyPlan::ThroughStockFails)
            ++c->gameCopiesStockFail;
        else if (plan == CopyPlan::Replace && replacedOk)
            ++c->gameCopiesReplaced;
        else
            ++c->gameCopiesFailed;
    }
    const std::string key = printf_string("%s|%u/%u/%ux%u/%d/%x|%u/%u/%ux%u/%d/%x|%s", kind, src.format, src.samples,
                                          src.width, src.height, src.widened ? 1 : 0, src.bind, dst.format, dst.samples,
                                          dst.width, dst.height, dst.widened ? 1 : 0, dst.bind, word);
    if (std::find(copySaid_.begin(), copySaid_.end(), key) != copySaid_.end())
        return;
    if (copySaid_.size() >= kCopySaidMax) {
        if (copyNotSaid_++ == 0)
            log(printf_string("session %u: copy: more than %u distinct copies or resolves: the rest only counted", sessions_,
                              kCopySaidMax));
        return;
    }
    copySaid_.push_back(key);
    log(printf_string("copy: %s %s -> %s in %s: %s", kind, side_text(src).c_str(), side_text(dst).c_str(),
                      place_text().c_str(), outcome.c_str()));
}

bool W0::on_copy(void* c, const SqvfrCopyCall* call) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    if (!call || !call->dst || !call->src)
        return false;
    w2_note_written(call->dst);
    w2_note_copy(context, *call);  // (W2: an eye's final copied into OpenComposite's swapchain image)
    if (resolveOn_) resolve_call(ResolveCallKind::Copy, call->dst, call->entry == SQVFR_D3D11_COPY_RESOURCE ? 0 : 1);
    copies_.written(call->dst);  // an asked-size copy of the destination is stale
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const CopySide src = side_of(call->src), dst = side_of(call->dst);
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    const auto eyeMs = [&](const CopySide& s) { return s.samples > 1 && s.askedW == W && s.askedH == H; };
    bool replaced = false;
    if (src.texture && dst.texture && (src.widened || dst.widened || eyeMs(src) || eyeMs(dst))) {
        const bool region = call->entry != SQVFR_D3D11_COPY_RESOURCE &&
                            (call->box || call->dstX || call->dstY || call->dstZ || call->dstSub || call->srcSub);
        const char* kind = call->entry == SQVFR_D3D11_COPY_RESOURCE           ? "CopyResource"
                           : call->entry == SQVFR_D3D11_COPY_SUBRESOURCE_REGION ? "CopySubresourceRegion"
                                                                                : "CopySubresourceRegion1";
        const bool drawable = (src.bind & D3D11_BIND_SHADER_RESOURCE) &&
                              (dst.bind & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL));
        const CopyPlan plan = plan_copy(src, dst, region, settings_.copyFix, drawable);
        std::string note;
        if (plan == CopyPlan::ThroughStockFails)
            note = src.samples != dst.samples ? "the sample counts differ"
                   : region                   ? "a region of a multisampled texture: only whole ones are copied"
                                              : "the game's own sizes differ";
        else if (plan == CopyPlan::Cannot)
            note = !(src.bind & D3D11_BIND_SHADER_RESOURCE)
                       ? printf_string("the source has bind 0x%x (no shader can read it), widen the destination too",
                                       src.bind)
                       : printf_string("destination has bind 0x%x, widen it", dst.bind);
        if (plan == CopyPlan::Replace) {
            const uint32_t w = std::min(src.askedW, dst.askedW), h = std::min(src.askedH, dst.askedH);
            std::string why;
            replaced = copies_.copy_part(context, static_cast<ID3D11Resource*>(call->dst),
                                         static_cast<ID3D11Resource*>(call->src), w, h, why);
            note = replaced ? printf_string("W0 copied the eye's part 0,0 %ux%u, every sample", w, h) : why;
        }
        copy_seen(kind, src, dst, plan, replaced, note);
    }
    const double ms = ms_since(start);
    counts_.gameCopyMs += ms;
    sinceSummary_.gameCopyMs += ms;
    return replaced;
}

bool W0::on_resolve_replace(void* c, void* dstRes, uint32_t dstSub, void* srcRes, uint32_t srcSub, uint32_t format) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    if (!dstRes || !srcRes)
        return false;
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const CopySide src = side_of(srcRes), dst = side_of(dstRes);
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    const auto eyeMs = [&](const CopySide& s) { return s.samples > 1 && s.askedW == W && s.askedH == H; };
    if (resolveOn_) resolve_rs(dstRes, srcRes);  // (0.9.18: the resolve watch's note)
    bool replaced = false;
    if (src.texture && dst.texture && (src.widened || dst.widened || eyeMs(src))) {
        const bool drawable = (src.bind & D3D11_BIND_SHADER_RESOURCE) && (dst.bind & D3D11_BIND_RENDER_TARGET);
        const CopyPlan plan = plan_resolve(src, dst, settings_.copyFix, drawable);
        if (fenceOn_ && srcRes == sceneResource_ && dst.samples == 1)  // (0.9.17: the resolve's kind, the marker)
            fence_resolve_seen(tracker_.eye(), dstRes, format);
        std::string note;
        if (plan == CopyPlan::ThroughStockFails)
            note = "the game's own sizes or sample counts differ";
        else if (plan == CopyPlan::Cannot)
            note = !(src.bind & D3D11_BIND_SHADER_RESOURCE)
                       ? printf_string("the source has bind 0x%x (no shader can read it)", src.bind)
                       : printf_string("destination has bind 0x%x (no render target)", dst.bind);
        if (plan == CopyPlan::Replace) {
            const uint32_t w = std::min(src.askedW, dst.askedW), h = std::min(src.askedH, dst.askedH);
            const bool sceneEye = srcRes == sceneResource_ && dst.samples == 1;
            // 0.9.19 (ac_resolve_fix): the eye's scene resolved with the game's own resolve draw instead of W0's plain
            // average, which flashes alpha-to-coverage fences pale (recon: ac/fence-flicker-resolve).
            const bool fixed = sceneEye && dstSub == 0 && srcSub == 0 &&
                               resolve_fix_rs(context, tracker_.eye(), dstRes, srcRes, format, w, h);
            std::string why;
            replaced = fixed || copies_.resolve_part(context, static_cast<ID3D11Resource*>(dstRes), dstSub,
                                                     static_cast<ID3D11Resource*>(srcRes), srcSub, format, w, h, why);
            note = fixed      ? printf_string("the game's resolve draw replayed over the eye's part 0,0 %ux%u", w, h)
                   : replaced ? printf_string("W0 resolved the eye's part 0,0 %ux%u as %s, the samples averaged", w, h,
                                              format_name(format).c_str())
                              : why;
            // W4 (0.8.0): the eye's scene colour resolved by the game itself: its post's resolve this frame (the box; a
            // fixed frame's seed, resolve_w4_seed, goes first at the chain's reset).
            if (replaced && sceneEye) {
                w4_note_resolve(dstRes, format);
                const int e = tracker_.eye();
                if (upStarted_ && (e == 0 || e == 1)) {  // (0.9.11: evaluated at the post's first draw)
                    upHwTarget_[e] = dstRes;
                    upHwFrame_[e] = current_;
                    upHwFormat_[e] = static_cast<DXGI_FORMAT>(format);
                }
            }
        }
        copy_seen("ResolveSubresource", src, dst, plan, replaced, note);
    }
    const double ms = ms_since(start);
    counts_.gameCopyMs += ms;
    sinceSummary_.gameCopyMs += ms;
    return replaced;
}

}  // namespace acmod
