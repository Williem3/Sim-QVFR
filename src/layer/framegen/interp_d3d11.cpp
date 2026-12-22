// Frame generation's D3D11 interpolation (Picture Perfect, layer/framegen/state.h): the history of real frames and
// the midpoint between two drawn into the output, and the held real frame presented in the slot after.
#include "layer/framegen/state.h"

#include <algorithm>
#include <cstring>

#include <d3d11.h>
#include <dxgi1_4.h>

#include "engine/context_hooks.h"
#include "engine/d3d11_state.h"
#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

void d3d11_interp_reset() { fg.warp.interp.valid = false; }

namespace {

// 82% DXGI VRAM headroom guard for D3D11 Picture Perfect history allocation (same policy as framegen_d3d12.cpp).
bool d3d11_interp_vram_ok(ID3D11Device* device, uint64_t extraBytes) {
    WarpPass::InterpHist& h = fg.warp.interp;
    if (h.vramCooldown > 0) {
        --h.vramCooldown;
        return false;
    }
    if (!h.adapter3Checked) {
        h.adapter3Checked = true;
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && SUCCEEDED(dxgiDev->GetAdapter(&adapter)))
            adapter.As(&h.adapter3);
    }
    if (!h.adapter3)
        return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(h.adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
        return true;
    const uint64_t limit = info.Budget * 82 / 100;
    if (info.CurrentUsage + extraBytes > limit) {
        h.vramCooldown = 120;
        if (!h.vramTripped) {
            h.vramTripped = true;
            logf("framegen: D3D11 interp: VRAM headroom guard tripped (usage %llu MB + %llu MB > 82%% of %llu MB "
                 "budget): falling back to Lowest Latency",
                 static_cast<unsigned long long>(info.CurrentUsage >> 20),
                 static_cast<unsigned long long>(extraBytes >> 20),
                 static_cast<unsigned long long>(info.Budget >> 20));
        }
        return false;
    }
    h.vramTripped = false;
    return true;
}

DXGI_FORMAT d3d11_typeless_of(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    default: return fmt;
    }
}

void d3d11_interp_log_skip(const char* why, HRESULT hr = S_OK) {
    WarpPass::InterpHist& h = fg.warp.interp;
    if (h.loggedSkip)
        return;
    h.loggedSkip = true;
    logf("framegen: D3D11 interp: skipped (%s, hr=0x%08x): falling back to Lowest Latency", why,
         static_cast<unsigned>(hr));
}

bool d3d11_interp_ensure_hist(ID3D11Device* device, ID3D11Texture2D* frameN, DXGI_FORMAT viewFmt,
                              const unsigned (&distW)[2], const unsigned (&distH)[2], size_t eyeCount) {
    WarpPass::InterpHist& h = fg.warp.interp;
    D3D11_TEXTURE2D_DESC fd{};
    frameN->GetDesc(&fd);
    const DXGI_FORMAT texFmt = d3d11_typeless_of(fd.Format);
    const bool needColor = !h.color[0] || !h.color[1] || h.colorW != fd.Width || h.colorH != fd.Height ||
                           h.colorFmt != texFmt || h.colorViewFmt != viewFmt;
    bool needDist[2] = {false, false};
    for (size_t i = 0; i < eyeCount; ++i)
        needDist[i] = !h.dist[i] || h.distW[i] != distW[i] || h.distH[i] != distH[i];
    if (!needColor && !needDist[0] && !needDist[1])
        return true;
    uint64_t extra = 0;
    const uint64_t bpp = (viewFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || viewFmt == DXGI_FORMAT_R16G16B16A16_UNORM ||
                          texFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS)
                             ? 8
                             : 4;
    if (needColor)
        extra += static_cast<uint64_t>(fd.Width) * fd.Height * bpp * 2;
    for (size_t i = 0; i < eyeCount; ++i)
        if (needDist[i])
            extra += static_cast<uint64_t>(distW[i]) * distH[i] * 2;
    if (!d3d11_interp_vram_ok(device, extra))
        return false;
    if (needColor) {
        for (int k = 0; k < 2; ++k) {
            h.color[k].Reset();
            h.colorSrv[k].Reset();
        }
        h.valid = false;
        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = fd.Width, cd.Height = fd.Height, cd.MipLevels = 1, cd.ArraySize = 1;
        cd.Format = texFmt;
        cd.SampleDesc.Count = 1;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = viewFmt;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        for (int k = 0; k < 2; ++k) {
            HRESULT hr = device->CreateTexture2D(&cd, nullptr, &h.color[k]);
            if (FAILED(hr)) {
                d3d11_interp_log_skip("CreateTexture2D for hist.color failed", hr);
                h.color[0].Reset();
                h.color[1].Reset();
                h.colorSrv[0].Reset();
                h.colorSrv[1].Reset();
                return false;
            }
            hr = device->CreateShaderResourceView(h.color[k].Get(), &sv, &h.colorSrv[k]);
            if (FAILED(hr)) {
                d3d11_interp_log_skip("CreateShaderResourceView for hist.color failed", hr);
                h.color[0].Reset();
                h.color[1].Reset();
                h.colorSrv[0].Reset();
                h.colorSrv[1].Reset();
                return false;
            }
        }
        h.colorW = fd.Width, h.colorH = fd.Height, h.colorFmt = texFmt, h.colorViewFmt = viewFmt;
    }
    for (size_t i = 0; i < eyeCount; ++i) {
        if (!needDist[i])
            continue;
        h.dist[i].Reset();
        h.distRtv[i].Reset();
        h.distSrv[i].Reset();
        h.valid = false;
        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = distW[i], dd.Height = distH[i], dd.MipLevels = 1, dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_R16_FLOAT;
        dd.SampleDesc.Count = 1;
        dd.Usage = D3D11_USAGE_DEFAULT;
        dd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device->CreateTexture2D(&dd, nullptr, &h.dist[i]);
        if (SUCCEEDED(hr))
            hr = device->CreateRenderTargetView(h.dist[i].Get(), nullptr, &h.distRtv[i]);
        if (SUCCEEDED(hr))
            hr = device->CreateShaderResourceView(h.dist[i].Get(), nullptr, &h.distSrv[i]);
        if (FAILED(hr)) {
            d3d11_interp_log_skip("CreateTexture2D/RTV/SRV for hist.dist failed", hr);
            h.dist[i].Reset();
            h.distRtv[i].Reset();
            h.distSrv[i].Reset();
            return false;
        }
        h.distW[i] = distW[i], h.distH[i] = distH[i];
    }
    return true;
}

}  // namespace

// D3D11 Picture Perfect (Interpolate) on the real slot: when N-1 is in history, renders midpoint N-0.5 into the next
// output chain image and releases it so next.EndFrame presents N-0.5; always updates history in-place with real frame N.
bool d3d11_interp_present(KeptFrame& k, XrTime displayTime) {
    ID3D11Device* device = session_device();
    if (!device || framegen_d3d12_active())
        return false;
    std::vector<KeptFrame::Source*> inPlace;
    for (KeptFrame::Source& s : k.sources)
        if (s.warp && s.original.imageArrayIndex == 0 && s.image)
            inPlace.push_back(&s);
    if (inPlace.empty() || inPlace.size() > 2)
        return false;
    const XrSwapchain out = inPlace[0]->original.swapchain;
    ID3D11Texture2D* frameN = inPlace[0]->image.Get();
    for (const KeptFrame::Source* s : inPlace)
        if (s->original.swapchain != out || s->image.Get() != frameN) {
            d3d11_interp_log_skip("eyes do not share one composed output image");
            return false;
        }
    if (!warp_ready(device) || !fg.warp.distPs || !fg.warp.interpPs) {
        d3d11_interp_log_skip("dist_ps or interp_ps shader not ready");
        return false;
    }
    unsigned distW[2] = {1, 1}, distH[2] = {1, 1};
    for (size_t i = 0; i < inPlace.size(); ++i) {
        const int ei = inPlace[i]->view & 1;
        distW[ei] = std::max(1u, (static_cast<unsigned>(inPlace[i]->geometry.outW) + 3u) / 4u);
        distH[ei] = std::max(1u, (static_cast<unsigned>(inPlace[i]->geometry.outH) + 3u) / 4u);
    }
    const DXGI_FORMAT viewFmt = static_cast<DXGI_FORMAT>(inPlace[0]->format);
    if (!d3d11_interp_ensure_hist(device, frameN, viewFmt, distW, distH, inPlace.size()))
        return false;

    WarpPass& w = fg.warp;
    WarpPass::InterpHist& h = w.interp;
    const int prevSlot = h.cur & 1;
    const int nextSlot = 1 - prevSlot;
    const bool prevValid =
        h.valid && h.color[prevSlot] && h.colorSrv[prevSlot] && h.realTime > 0 && h.realTime != displayTime;

    ID3D11Texture2D* target = nullptr;
    if (prevValid) {
        target = v4d3d11_framegen_acquire_any(out);
        if (!target) {
            d3d11_interp_log_skip("v4d3d11_framegen_acquire_any returned null on real slot");
            return false;
        }
    }

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;
    const int timing = prevValid ? gpu_timing_start(fg.gpu, device, context.Get()) : -1;

    // Copy real frame N into nextSlot FIRST so reading real N and overwriting target (even if target == frameN) has
    // zero read/write hazard, while prevSlot still holds real N-1.
    context->CopyResource(h.color[nextSlot].Get(), frameN);

    d3d11_state::Spec spec;
    spec.parts = d3d11_state::kAll;
    spec.vsCb = spec.psCb = spec.csCb = {0, D3D11StateGuard::kCbs};
    spec.vsSrv = spec.psSrv = spec.csSrv = {0, D3D11StateGuard::kSrvs};
    spec.vsSamplers = spec.psSamplers = spec.csSamplers = {0, D3D11StateGuard::kSamplers};
    spec.csUavs = {0, D3D11StateGuard::kUavs};
    spec.instances = true;
    spec.emptyRects = true;
    spec.unbindFirst = true;
    D3D11StateGuard guard(context.Get(), spec);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->PSSetSamplers(0, 1, w.sampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, w.constants.GetAddressOf());
    context->VSSetShader(w.vs.Get(), nullptr, 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const auto make_eye_constants = [&](const KeptFrame::Source& s, int ei, bool focus, WarpConstants& c) {
        c = {};
        D3D11_TEXTURE2D_DESC sd{};
        s.image->GetDesc(&sd);
        const WarpGeometry& g = s.geometry;
        const auto scale = warp_vector_scale(g);
        const WarpThresholds thr = warp_thresholds(warpSettings.suppression);
        std::memcpy(c.outTan, g.outTan, sizeof(c.outTan));
        std::memcpy(c.outerTan, g.outerTan, sizeof(c.outerTan));
        c.size[0] = g.outW, c.size[1] = g.outH;
        c.size[2] = static_cast<float>(s.texW), c.size[3] = static_cast<float>(s.texH);
        c.src[0] = static_cast<float>(s.original.imageRect.offset.x);
        c.src[1] = static_cast<float>(s.original.imageRect.offset.y);
        c.src[2] = static_cast<float>(sd.Width), c.src[3] = static_cast<float>(sd.Height);
        c.dst[0] = static_cast<float>(s.original.imageRect.offset.x);
        c.dst[1] = static_cast<float>(s.original.imageRect.offset.y);
        c.dst[2] = g.outW * static_cast<float>(warpSettings.motionLimitPercent) / 100.0f;
        c.dst[3] = 0.5f;
        c.dsz[0] = static_cast<float>(s.dstW), c.dsz[1] = static_cast<float>(s.dstH);
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio;
        c.thr[3] = warpSettings.softBlend ? 1.0f : 0.0f;
        c.misc[0] = scale.x, c.misc[1] = scale.y;
        c.misc[2] = static_cast<float>(warpSettings.debug), c.misc[3] = s.depthTerms[0];
        c.misc2[0] = s.depthTerms[1], c.misc2[1] = kWarpStill, c.misc2[2] = s.depthReversed ? 1.0f : 0.0f;
        c.jit[0] = s.jitter[0], c.jit[1] = s.jitter[1];
        const auto headConstants = [](WarpConstants& k, const WarpHead& hd, const float (&tan)[4], float vecW,
                                      float vecH, unsigned texW, unsigned texH, float jx, float jy) {
            k.hmMisc[0] = hd.on && texW && texH && vecW > 0 && vecH > 0 ? 1.0f : 0.0f;
            if (k.hmMisc[0] <= 0)
                return;
            for (int r = 0; r < 3; ++r) {
                float* row = r == 0 ? k.hm0 : r == 1 ? k.hm1 : k.hm2;
                row[0] = hd.turn[r * 3], row[1] = hd.turn[r * 3 + 1], row[2] = hd.turn[r * 3 + 2], row[3] = hd.move[r];
            }
            std::memcpy(k.hmTan, tan, sizeof(k.hmTan));
            std::memcpy(k.hmPrev, hd.prevTan, sizeof(k.hmPrev));
            k.hmSize[0] = vecW / static_cast<float>(texW), k.hmSize[1] = vecH / static_cast<float>(texH);
            k.hmSize[2] = vecW, k.hmSize[3] = vecH;
            k.hmMisc[1] = jx, k.hmMisc[2] = jy;
        };
        const int headMode = warpSettings.headRemoval;
        const WarpHead& outerHead = headMode == 6 ? s.headSwapped : s.head;
        headConstants(c, outerHead, g.outerTan, g.vecW, g.vecH, s.texW, s.texH, s.jitter[0], s.jitter[1]);
        warp_head_removal_scale(headMode, c.hmVar[0], c.hmVar[1]);
        c.hmVar[2] = headMode != 0 ? 1.0f : 0.0f;
        if (headMode == 6)
            c.hmVar[0] = c.hmVar[1] = 1;
        if (focus) {
            std::memcpy(c.focusTan, s.focusTan, sizeof(c.focusTan));
            for (int r = 0; r < 3; ++r) {
                float* row = r == 0 ? c.rot0 : r == 1 ? c.rot1 : c.rot2;
                row[0] = s.focusRotation[r * 3], row[1] = s.focusRotation[r * 3 + 1],
                row[2] = s.focusRotation[r * 3 + 2];
            }
            c.focus[0] = 1, c.focus[1] = s.focusFeather;
            c.focus[2] = static_cast<float>(s.focusTexW), c.focus[3] = static_cast<float>(s.focusTexH);
            c.jit[2] = s.jitter[2], c.jit[3] = s.jitter[3];
        }
        c.cnt[0] = trim_on(warpSettings.trimCounts) ? static_cast<float>(kWarpCountMaskTrimmed) : 0.0f;
        c.cnt[1] = warpSettings.disocclusionBg ? 1.0f : 0.0f;
        w.countEvery = warp_count_every(c.cnt[0] > 0 ? kWarpCountMaskTrimmed : kWarpCountMaskDefault);
        float turn[9];
        warp_turn(h.orientation[ei], s.orientation, turn);
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hrot0 : r == 1 ? c.hrot1 : c.hrot2;
            row[0] = turn[r * 3], row[1] = turn[r * 3 + 1], row[2] = turn[r * 3 + 2];
        }
        c.hist[0] = prevValid ? 1.0f : 0.0f;
        c.hist[1] = static_cast<float>(distW[ei]), c.hist[2] = static_cast<float>(distH[ei]);
        c.hist[3] = kWarpColourMismatch;
    };

    WarpConstants eyeC[2]{};
    bool eyeFocus[2] = {false, false};
    if (prevValid) {
        warp_counts_read(context.Get());
        static const uint32_t zero[kWarpCountsTotal] = {};
        context->UpdateSubresource(w.counts.Get(), 0, nullptr, zero, 0, 0);
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> outRtv = cached_rtv(device, target, inPlace[0]->format);
        bool drewAll = h.colorSrv[nextSlot] && outRtv;
        for (size_t i = 0; i < inPlace.size() && drewAll; ++i) {
            const KeptFrame::Source& s = *inPlace[i];
            const int ei = s.view & 1;
            const bool focus = s.focusMotion && s.focusDepth && push_map(device, 2 + ei, s.focusTexW, s.focusTexH);
            if (!push_map(device, ei, s.texW, s.texH)) {
                drewAll = false;
                break;
            }
            eyeFocus[i] = focus;
            make_eye_constants(s, ei, focus, eyeC[i]);
            WarpConstants& c = eyeC[i];
            draw_push(context.Get(), ei, c, s.motion.Get(), s.depth.Get());
            if (focus) {
                WarpConstants fc = c;
                fc.size[2] = static_cast<float>(s.focusTexW), fc.size[3] = static_cast<float>(s.focusTexH);
                fc.misc[0] = s.focusScale[0], fc.misc[1] = s.focusScale[1];
                const int headMode = warpSettings.headRemoval;
                const WarpHead& fh = headMode == 6 ? s.focusHeadSwapped : s.focusHead;
                fc.hmMisc[0] = fh.on && s.focusTexW && s.focusTexH && s.focusVecW > 0 && s.focusVecH > 0 ? 1.0f : 0.0f;
                if (fc.hmMisc[0] > 0) {
                    for (int r = 0; r < 3; ++r) {
                        float* row = r == 0 ? fc.hm0 : r == 1 ? fc.hm1 : fc.hm2;
                        row[0] = fh.turn[r * 3], row[1] = fh.turn[r * 3 + 1], row[2] = fh.turn[r * 3 + 2],
                        row[3] = fh.move[r];
                    }
                    std::memcpy(fc.hmTan, s.focusTan, sizeof(fc.hmTan));
                    std::memcpy(fc.hmPrev, fh.prevTan, sizeof(fc.hmPrev));
                    fc.hmSize[0] = s.focusVecW / static_cast<float>(s.focusTexW);
                    fc.hmSize[1] = s.focusVecH / static_cast<float>(s.focusTexH);
                    fc.hmSize[2] = s.focusVecW, fc.hmSize[3] = s.focusVecH;
                    fc.hmMisc[1] = s.jitter[2], fc.hmMisc[2] = s.jitter[3];
                }
                draw_push(context.Get(), 2 + ei, fc, s.focusMotion.Get(), s.focusDepth.Get());
                ++w.focusWarped;
            }
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uiSrv;
            if (s.uiMask)
                uiSrv = cached_srv(device, s.uiMask.Get(), DXGI_FORMAT_R8_UNORM);
            if (uiSrv) {
                c.ui[0] = 1;
                std::memcpy(c.uiOuter, s.uiOuter, sizeof(c.uiOuter));
                std::memcpy(c.uiFocus, s.uiFocus, sizeof(c.uiFocus));
                ++w.uiMasked;
            }
            const bool focusReactive = focus && s.focusReactive;
            if (s.reactive || focusReactive) {
                c.react[0] = s.reactive ? 1.0f : 0.0f;
                c.react[1] = focusReactive ? 1.0f : 0.0f;
                c.react[2] = warpSettings.reactiveThreshold;
                c.react[3] = static_cast<float>(reactive_bits());
                c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
                ++w.reactiveEyes;
                w.focusReactiveEyes += focusReactive ? 1 : 0;
            }
            const bool outerGlass = s.glassOpaque && s.glassComposed;
            const bool focusGlass = focus && s.focusGlassOpaque && s.focusGlassComposed;
            if (outerGlass || focusGlass) {
                c.glass[0] = outerGlass ? 1.0f : 0.0f;
                c.glass[1] = focusGlass ? 1.0f : 0.0f;
                c.glass[2] = warpSettings.glassThreshold;
                c.glass[3] = static_cast<float>(warp_glass_mode_run(warpSettings.glassMode));
                ++w.glassEyes;
                w.focusGlassEyes += focusGlass ? 1 : 0;
            }
            context->UpdateSubresource(w.constants.Get(), 0, nullptr, &c, 0, 0);
            const D3D11_VIEWPORT vp{static_cast<float>(s.original.imageRect.offset.x),
                                    static_cast<float>(s.original.imageRect.offset.y), static_cast<float>(s.dstW),
                                    static_cast<float>(s.dstH), 0, 1};
            context->RSSetViewports(1, &vp);
            ID3D11UnorderedAccessView* uavs[1] = {w.countsUav.Get()};
            context->OMSetRenderTargetsAndUnorderedAccessViews(1, outRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
            ID3D11ShaderResourceView* in[15] = {
                h.colorSrv[nextSlot].Get(), w.pushSrv[ei].Get(), s.depth.Get(), focus ? w.pushSrv[2 + ei].Get() : nullptr,
                focus ? s.focusDepth.Get() : nullptr, nullptr, uiSrv.Get(), s.reactive.Get(),
                focusReactive ? s.focusReactive.Get() : nullptr, outerGlass ? s.glassOpaque.Get() : nullptr,
                outerGlass ? s.glassComposed.Get() : nullptr, focusGlass ? s.focusGlassOpaque.Get() : nullptr,
                focusGlass ? s.focusGlassComposed.Get() : nullptr, h.colorSrv[prevSlot].Get(), h.distSrv[ei].Get()};
            context->PSSetShaderResources(0, 15, in);
            context->PSSetShader(w.interpPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[15] = {};
            context->PSSetShaderResources(0, 15, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        if (drewAll && !w.pending[w.next]) {
            context->CopyResource(w.read[w.next].Get(), w.counts.Get());
            w.readSeq[w.next] = fg.ringCount;
            w.pending[w.next] = true;
            w.next = (w.next + 1) % WarpPass::kReads;
        }
        if (drewAll) {
            w.warped += inPlace.size();
            w.inPlace += inPlace.size();
        }
    }

    // Update quarter-res linear distance per eye and advance cur to nextSlot (already holds real frame N).
    for (size_t i = 0; i < inPlace.size(); ++i) {
        const KeptFrame::Source& s = *inPlace[i];
        const int ei = s.view & 1;
        if (!prevValid) {
            eyeFocus[i] = s.focusMotion && s.focusDepth != nullptr;
            make_eye_constants(s, ei, eyeFocus[i], eyeC[i]);
        }
        WarpConstants dc = eyeC[i];
        dc.hist[1] = static_cast<float>(distW[ei]), dc.hist[2] = static_cast<float>(distH[ei]);
        context->UpdateSubresource(w.constants.Get(), 0, nullptr, &dc, 0, 0);
        const D3D11_VIEWPORT dvp{0, 0, static_cast<float>(distW[ei]), static_cast<float>(distH[ei]), 0, 1};
        context->RSSetViewports(1, &dvp);
        context->OMSetRenderTargets(1, h.distRtv[ei].GetAddressOf(), nullptr);
        ID3D11ShaderResourceView* din[5] = {nullptr, nullptr, s.depth.Get(), nullptr,
                                            eyeFocus[i] ? s.focusDepth.Get() : nullptr};
        context->PSSetShaderResources(0, 5, din);
        context->PSSetShader(w.distPs.Get(), nullptr, 0);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* dnone[5] = {};
        context->PSSetShaderResources(0, 5, dnone);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        std::memcpy(h.orientation[ei], s.orientation, sizeof(s.orientation));
    }
    h.cur = nextSlot;
    h.realTime = displayTime;
    h.valid = true;

    if (prevValid) {
        gpu_timing_end(fg.gpu, context.Get(), timing);
        v4d3d11_framegen_release(out);
        if (!h.loggedActive) {
            h.loggedActive = true;
            logf("framegen: D3D11 interp: active (%ux%u, texFmt %u, viewFmt %u, dist %ux%u)", h.colorW, h.colorH,
                 static_cast<unsigned>(h.colorFmt), static_cast<unsigned>(h.colorViewFmt), distW[0], distH[0]);
        }
        return true;
    }
    return false;
}

// D3D11 Picture Perfect (Interpolate) on the intermediate slot: copies held real frame N into the output chain.
bool d3d11_present_held(KeptFrame& k) {
    WarpPass::InterpHist& h = fg.warp.interp;
    const int curSlot = h.cur & 1;
    if (!h.valid || !h.color[curSlot])
        return false;
    ID3D11Device* device = session_device();
    if (!device)
        return false;
    XrSwapchain out = XR_NULL_HANDLE;
    size_t count = 0;
    for (const KeptFrame::Source& s : k.sources) {
        if (s.warp && s.original.imageArrayIndex == 0 && s.image) {
            if (out == XR_NULL_HANDLE)
                out = s.original.swapchain;
            else if (s.original.swapchain != out)
                return false;
            ++count;
        }
    }
    if (out == XR_NULL_HANDLE)
        return false;
    ID3D11Texture2D* target = v4d3d11_framegen_acquire(out);
    if (!target)
        return false;
    const int64_t t0 = fg_qpc_ns();
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;
    const int timing = gpu_timing_start(fg.gpu, device, context.Get());
    context->CopyResource(target, h.color[curSlot].Get());
    gpu_timing_end(fg.gpu, context.Get(), timing);
    v4d3d11_framegen_release(out);
    fg.copied += count;
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
    return true;
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
