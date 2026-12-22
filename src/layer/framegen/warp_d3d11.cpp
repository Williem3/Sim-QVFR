// Frame generation's D3D11 warp (layer/framegen/state.h): the warp's shaders and views, the push maps, and frame N's
// composed eye extrapolated into the slot between (warp_draw).
#include "layer/framegen/state.h"

#include <algorithm>
#include <cstring>

#include <d3d11.h>
#include <d3dcompiler.h>

#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

// The warp's shaders and buffers, made at first use. False: not to be had (the views are copied).
bool warp_ready(ID3D11Device* device) {
    WarpPass& w = fg.warp;
    if (w.tried)
        return w.ready;
    w.tried = true;
    Microsoft::WRL::ComPtr<ID3DBlob> vs, ps, pushPs, lumaPs, copyPs, diagPs, errors;
    const auto compile = [&](const char* entry, const char* profile, Microsoft::WRL::ComPtr<ID3DBlob>& code) {
        errors.Reset();
        if (SUCCEEDED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "framegen-warp", nullptr, nullptr, entry, profile, 0,
                                 0, &code, &errors)))
            return true;
        logf("framegen: the warp's shader %s didn't compile: %s", entry,
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return false;
    };
    if (!compile("vs", "vs_5_0", vs) || !compile("ps", "ps_5_0", ps) || !compile("push_ps", "ps_5_0", pushPs) ||
        !compile("luma_ps", "ps_5_0", lumaPs) || !compile("copy_ps", "ps_5_0", copyPs) ||
        !compile("diag_ps", "ps_5_0", diagPs))
        return false;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(WarpConstants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC counts{};
    counts.ByteWidth = kWarpCountsTotal * 4;  // 16 counters (the shader's byte offsets 0-60), the mask's histogram
    counts.Usage = D3D11_USAGE_DEFAULT;
    counts.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    counts.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = kWarpCountsTotal;
    uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_BUFFER_DESC staging{};
    staging.ByteWidth = kWarpCountsTotal * 4;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    bool ok = SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &w.vs)) &&
              SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &w.ps)) &&
              SUCCEEDED(device->CreatePixelShader(pushPs->GetBufferPointer(), pushPs->GetBufferSize(), nullptr, &w.pushPs)) &&
              SUCCEEDED(device->CreatePixelShader(lumaPs->GetBufferPointer(), lumaPs->GetBufferSize(), nullptr, &w.lumaPs)) &&
              SUCCEEDED(device->CreatePixelShader(copyPs->GetBufferPointer(), copyPs->GetBufferSize(), nullptr, &w.copyPs)) &&
              SUCCEEDED(device->CreatePixelShader(diagPs->GetBufferPointer(), diagPs->GetBufferSize(), nullptr, &w.diagPs)) &&
              SUCCEEDED(device->CreateBuffer(&cb, nullptr, &w.constants)) &&
              SUCCEEDED(device->CreateBuffer(&counts, nullptr, &w.counts)) &&
              SUCCEEDED(device->CreateUnorderedAccessView(w.counts.Get(), &uav, &w.countsUav)) &&
              SUCCEEDED(device->CreateSamplerState(&sd, &w.sampler));
    for (int i = 0; i < WarpPass::kReads && ok; ++i)
        ok = SUCCEEDED(device->CreateBuffer(&staging, nullptr, &w.read[i]));
    if (!ok) {
        log_line("framegen: the warp's resources couldn't be made: the slots between are copies");
        return false;
    }
    // Bidirectional interpolation shaders (Picture Perfect): optional — if compilation fails, Lowest Latency still runs.
    {
        Microsoft::WRL::ComPtr<ID3DBlob> distPs, interpPs;
        const auto compile_interp = [&](const char* entry, Microsoft::WRL::ComPtr<ID3DBlob>& code) {
            errors.Reset();
            if (SUCCEEDED(D3DCompile(kInterpShader, sizeof(kInterpShader) - 1, "framegen-interp", nullptr, nullptr, entry,
                                     "ps_5_0", 0, 0, &code, &errors)))
                return true;
            logf("framegen: D3D11 interp shader %s didn't compile: %s", entry,
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return false;
        };
        if (compile_interp("dist_ps", distPs) && compile_interp("interp_ps", interpPs)) {
            if (FAILED(device->CreatePixelShader(distPs->GetBufferPointer(), distPs->GetBufferSize(), nullptr, &w.distPs)) ||
                FAILED(device->CreatePixelShader(interpPs->GetBufferPointer(), interpPs->GetBufferSize(), nullptr,
                                                 &w.interpPs))) {
                w.distPs.Reset();
                w.interpPs.Reset();
            }
        }
    }
    w.ready = true;
    const WarpThresholds t = warp_thresholds(warpSettings.suppression);
    logf("framegen: extrapolation ready (half a game frame on along the game's vectors, a push map at the vectors' size, "
         "%d fixed-point steps, still under %.2f px; push at most %d%% of the view's width; suppression %d: unsettled over "
         "%.2f px, or %.1f px apart and %.2fx farther; the colour check from a luma mismatch of %.2f, against the real frame "
         "before at half size; a reactive mask (the game's, e.g. its DLSS bias mask: particles, smoke, spray) keeps frame "
         "N's own pixel %s; debug %d%s)",
         kWarpIterations, kWarpStill, warpSettings.motionLimitPercent, warpSettings.suppression, t.residualPx, t.motionPx, t.depthRatio,
         kWarpColourMismatch, reactive_mode_text().c_str(), warpSettings.debug,
         warpSettings.debug == 1 ? ": tints: green moved, red suppressed, cyan held by the colour check, magenta an edge, "
                                   "yellow held as reactive (and the game's UI mask)"
         : warpSettings.debug == 2 ? ": the push as colour; yellow held as reactive (and the game's UI mask)"
                                   : "");
    return true;
}

void reactive_probe_read(ID3D11DeviceContext* context);
void head_probe_read(ID3D11DeviceContext* context);

// The counts of earlier slots read back without waiting.
void warp_counts_read(ID3D11DeviceContext* context) {
    WarpPass& w = fg.warp;
    for (int i = 0; i < WarpPass::kReads; ++i) {
        if (!w.pending[i])
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (context->Map(w.read[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK)
            continue;
        const auto* u = static_cast<const uint32_t*>(m.pData);
        w.sampled += u[0];
        w.suppressed += u[1];
        w.moved += u[2];
        w.edges += u[3];
        w.focusEdges += u[10];
        w.focusSampled += u[11];
        w.held += u[4];
        w.uiHeld += u[5];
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
        if (fg.ringCount - w.readSeq[i] < static_cast<uint64_t>(Framegen::kRing)) {  // still in the ring: its numbers
            Framegen::SlotRecord& r = fg.ring[w.readSeq[i] % Framegen::kRing];
            r.sampled = u[0];
            r.changedOuter = u[6];
            r.changedFocus = u[7];
            r.genSum = u[8];
            r.frameSum = u[9];
        }
        context->Unmap(w.read[i].Get(), 0);
        w.pending[i] = false;
    }
    reactive_probe_read(context);
    head_probe_read(context);
}

// A kept view of `texture` (a shader resource or a render target, in `format`), made at its first use.
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_srv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format);
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cached_rtv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format);

namespace {

WarpPass::CachedView* cached_view(ID3D11Texture2D* texture, int64_t format) {
    WarpPass& w = fg.warp;
    for (WarpPass::CachedView& v : w.views)
        if (v.texture == texture && v.format == format) {
            v.used = ++w.viewClock;
            return &v;
        }
    if (w.views.size() >= WarpPass::kCachedViews) {
        auto oldest = std::min_element(w.views.begin(), w.views.end(),
                                       [](const auto& a, const auto& b) { return a.used < b.used; });
        w.views.erase(oldest);
    }
    WarpPass::CachedView v;
    v.texture = texture;
    v.format = format;
    v.used = ++w.viewClock;
    w.views.push_back(v);
    return &w.views.back();
}

}  // namespace

Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_srv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format) {
    WarpPass::CachedView* v = cached_view(texture, format);
    if (!v->srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = static_cast<DXGI_FORMAT>(format);
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(texture, &sv, &v->srv);
    }
    return v->srv;
}

Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cached_rtv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format) {
    WarpPass::CachedView* v = cached_view(texture, format);
    if (!v->rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = static_cast<DXGI_FORMAT>(format);
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(texture, &rv, &v->rtv);
    }
    return v->rtv;
}

// A push map (push_ps) for view `slot` (0-1 the eyes' outer views, 2-3 their focus views) at w x h: made or made
// again for a new size. False: not to be had.
bool push_map(ID3D11Device* device, int slot, unsigned w, unsigned h) {
    WarpPass& p = fg.warp;
    if (p.push[slot] && p.pushW[slot] == w && p.pushH[slot] == h)
        return true;
    p.push[slot].Reset();
    p.pushRtv[slot].Reset();
    p.pushSrv[slot].Reset();
    D3D11_TEXTURE2D_DESC pd{};
    pd.Width = w, pd.Height = h, pd.MipLevels = pd.ArraySize = 1;
    pd.Format = DXGI_FORMAT_R16G16_FLOAT;
    pd.SampleDesc.Count = 1;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&pd, nullptr, &p.push[slot])) ||
        FAILED(device->CreateRenderTargetView(p.push[slot].Get(), nullptr, &p.pushRtv[slot])) ||
        FAILED(device->CreateShaderResourceView(p.push[slot].Get(), nullptr, &p.pushSrv[slot]))) {
        p.push[slot].Reset();
        return false;
    }
    p.pushW[slot] = w, p.pushH[slot] = h;
    return true;
}

// push_ps for one view: its vectors and depth into its push map (`c` its constants: the scale and the map's size).
void draw_push(ID3D11DeviceContext* context, int slot, const WarpConstants& c, ID3D11ShaderResourceView* vectors,
               ID3D11ShaderResourceView* depth) {
    WarpPass& w = fg.warp;
    context->UpdateSubresource(w.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT pvp{0, 0, static_cast<float>(w.pushW[slot]), static_cast<float>(w.pushH[slot]), 0, 1};
    context->RSSetViewports(1, &pvp);
    context->OMSetRenderTargets(1, w.pushRtv[slot].GetAddressOf(), nullptr);
    ID3D11ShaderResourceView* vin[3] = {nullptr, vectors, depth};
    context->PSSetShaderResources(0, 3, vin);
    context->PSSetShader(w.pushPs.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none[3] = {};
    context->PSSetShaderResources(0, 3, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

namespace {

// The colour check's luma texture `l` at w x h: made or made again for a new size (its frame forgotten).
bool luma_texture(ID3D11Device* device, WarpPass::Luma& l, unsigned w, unsigned h) {
    if (l.texture && l.w == w && l.h == h)
        return true;
    l = WarpPass::Luma{};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w, d.Height = h, d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &l.texture)) ||
        FAILED(device->CreateRenderTargetView(l.texture.Get(), nullptr, &l.rtv)) ||
        FAILED(device->CreateShaderResourceView(l.texture.Get(), nullptr, &l.srv))) {
        l = WarpPass::Luma{};
        return false;
    }
    l.w = w, l.h = h;
    return true;
}

}  // namespace

// Frame N's composed eye `s` extrapolated into `target` at (x, y). On the game's immediate context, its state
// guarded by the caller. False: not drawn (the caller copies).
bool warp_draw(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, ID3D11Texture2D* target,
               int64_t format, int32_t x, int32_t y) {
    WarpPass& w = fg.warp;
    if (s.original.imageArrayIndex != 0)  // (the composed output is never an array)
        return false;
    const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colour = cached_srv(device, s.image.Get(), format);
    const Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv = cached_rtv(device, target, format);
    const int e = s.view & 1;
    if (!colour || !rtv || !push_map(device, e, s.texW, s.texH))
        return false;
    const bool focus = s.focusMotion && push_map(device, 2 + e, s.focusTexW, s.focusTexH);
    D3D11_TEXTURE2D_DESC desc;
    s.image->GetDesc(&desc);
    const WarpGeometry& g = s.geometry;
    const WarpThresholds t = warp_thresholds(warpSettings.suppression);
    const Vec2 scale = warp_vector_scale(g);
    WarpConstants c{};
    std::memcpy(c.outTan, g.outTan, sizeof(c.outTan));
    std::memcpy(c.outerTan, g.outerTan, sizeof(c.outerTan));
    c.size[0] = g.outW, c.size[1] = g.outH, c.size[2] = static_cast<float>(s.texW), c.size[3] = static_cast<float>(s.texH);
    c.src[0] = static_cast<float>(s.original.imageRect.offset.x);
    c.src[1] = static_cast<float>(s.original.imageRect.offset.y);
    c.src[2] = static_cast<float>(desc.Width);
    c.src[3] = static_cast<float>(desc.Height);
    c.dst[0] = static_cast<float>(x);
    c.dst[1] = static_cast<float>(y);
    c.dsz[0] = static_cast<float>(s.dstW);
    c.dsz[1] = static_cast<float>(s.dstH);
    c.dst[2] = g.outW * static_cast<float>(std::clamp(warpSettings.motionLimitPercent, 1, 50)) / 100.0f;
    c.dst[3] = fg.fraction;  // this slot's share of the vectors' span (warp_fraction)
    c.thr[0] = t.residualPx, c.thr[1] = t.motionPx, c.thr[2] = t.depthRatio;
    c.thr[3] = t.on && warpSettings.softBlend ? 1.0f : 0.0f;  // framegen_warp_soft_blend 0: no blend with frame N's pixel
    c.misc[0] = scale.x, c.misc[1] = scale.y, c.misc[2] = static_cast<float>(warpSettings.debug), c.misc[3] = s.depthTerms[0];
    c.misc2[0] = s.depthTerms[1];
    c.misc2[1] = kWarpStill;
    c.misc2[2] = s.depthReversed ? 1.0f : 0.0f;
    c.jit[0] = s.jitter[0], c.jit[1] = s.jitter[1];  // read where the jittered depth and vectors hold the point
    // The head's own motion out of the vectors (push_ps head_vector), each view with its own.
    const auto headConstants = [](WarpConstants& k, const WarpHead& h, const float (&tan)[4], float vecW, float vecH,
                                  unsigned texW, unsigned texH, float jx, float jy) {
        k.hmMisc[0] = h.on && texW && texH && vecW > 0 && vecH > 0 ? 1.0f : 0.0f;
        if (k.hmMisc[0] <= 0)
            return;
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? k.hm0 : r == 1 ? k.hm1 : k.hm2;
            row[0] = h.turn[r * 3], row[1] = h.turn[r * 3 + 1], row[2] = h.turn[r * 3 + 2], row[3] = h.move[r];
        }
        std::memcpy(k.hmTan, tan, sizeof(k.hmTan));
        std::memcpy(k.hmPrev, h.prevTan, sizeof(k.hmPrev));
        k.hmSize[0] = vecW / static_cast<float>(texW), k.hmSize[1] = vecH / static_cast<float>(texH);
        k.hmSize[2] = vecW, k.hmSize[3] = vecH;
        k.hmMisc[1] = jx, k.hmMisc[2] = jy;
    };
    // framegen_head_removal: which convention is subtracted (0 none; 6 the poses swapped: their own head_vector).
    const int headMode = warpSettings.headRemoval;
    const WarpHead& outerHead = headMode == 6 ? s.headSwapped : s.head;
    const WarpHead& focusHead = headMode == 6 ? s.focusHeadSwapped : s.focusHead;
    headConstants(c, outerHead, g.outerTan, g.vecW, g.vecH, s.texW, s.texH, s.jitter[0], s.jitter[1]);
    warp_head_removal_scale(headMode, c.hmVar[0], c.hmVar[1]);
    c.hmVar[2] = headMode != 0 ? 1.0f : 0.0f;
    if (headMode == 6)
        c.hmVar[0] = c.hmVar[1] = 1;
    context->PSSetSamplers(0, 1, w.sampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, w.constants.GetAddressOf());
    context->VSSetShader(w.vs.Get(), nullptr, 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    draw_push(context, e, c, s.motion.Get(), s.depth.Get());  // the outer view's push map, at its vectors' size
    // The head removal check (once a stats window per view, a frame with the head moving): the vectors as made.
    head_probe(device, context, e, s.motion.Get(), s.depth.Get(), s.head, s.headSwapped, g.outerTan, g.vecW, g.vecH,
               s.jitter[0], s.jitter[1], s);
    if (focus) {  // the focus view's own, at its vectors' size: its vectors scaled from its pixels to the output's
        WarpConstants fc = c;
        fc.size[2] = static_cast<float>(s.focusTexW);
        fc.size[3] = static_cast<float>(s.focusTexH);
        fc.misc[0] = s.focusScale[0];
        fc.misc[1] = s.focusScale[1];
        headConstants(fc, focusHead, s.focusTan, s.focusVecW, s.focusVecH, s.focusTexW, s.focusTexH, s.jitter[2],
                      s.jitter[3]);
        draw_push(context, 2 + e, fc, s.focusMotion.Get(), s.focusDepth.Get());
        head_probe(device, context, 2 + e, s.focusMotion.Get(), s.focusDepth.Get(), s.focusHead, s.focusHeadSwapped,
                   s.focusTan, s.focusVecW, s.focusVecH, s.jitter[2], s.jitter[3], s);
        std::memcpy(c.focusTan, s.focusTan, sizeof(c.focusTan));
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.rot0 : r == 1 ? c.rot1 : c.rot2;
            row[0] = s.focusRotation[r * 3], row[1] = s.focusRotation[r * 3 + 1], row[2] = s.focusRotation[r * 3 + 2];
        }
        c.focus[0] = 1;
        c.focus[1] = s.focusFeather;
        c.focus[2] = static_cast<float>(s.focusTexW);
        c.focus[3] = static_cast<float>(s.focusTexH);
        c.jit[2] = s.jitter[2], c.jit[3] = s.jitter[3];
        ++w.focusWarped;
    }
    cost_mark(kCostPush);
    // The warp's counted pixels (its statistics): every 16th each way with framegen_trim_counts on the D3D12 backend.
    c.cnt[0] = trim_on(warpSettings.trimCounts) ? static_cast<float>(kWarpCountMaskTrimmed) : 0.0f;
    c.cnt[1] = warpSettings.disocclusionBg ? 1.0f : 0.0f;
    w.countEvery = warp_count_every(c.cnt[0] > 0 ? kWarpCountMaskTrimmed : kWarpCountMaskDefault);
    // The colour check: the real frame before N's luma, kept at its first warp, with the head's turn since.
    const unsigned lumaW = (static_cast<unsigned>(g.outW) + 1) / 2, lumaH = (static_cast<unsigned>(g.outH) + 1) / 2;
    int before = -1;
    for (int k = 0; k < 2; ++k) {
        const WarpPass::Luma& l = w.luma[e][k];
        if (l.texture && l.w == lumaW && l.h == lumaH && fg.previousRealTime > 0 && l.time == fg.previousRealTime)
            before = k;
    }
    ID3D11ShaderResourceView* histSrv = nullptr;
    if (before >= 0) {
        const WarpPass::Luma& l = w.luma[e][before];
        float turn[9];
        warp_turn(l.orientation, s.orientation, turn);
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hrot0 : r == 1 ? c.hrot1 : c.hrot2;
            row[0] = turn[r * 3], row[1] = turn[r * 3 + 1], row[2] = turn[r * 3 + 2];
        }
        c.hist[0] = 1;
        c.hist[1] = static_cast<float>(lumaW);
        c.hist[2] = static_cast<float>(lumaH);
        c.hist[3] = kWarpColourMismatch;
        histSrv = l.srv.Get();
        ++w.checked;
    }
    // The head's motion to the slot (its predicted pose): drawn here, the slot's pose submitted (end_generated).
    if (warpSettings.head && fg.slotPoseValid && e < 2) {
        const XrPosef& p = fg.slotPose[e];
        const float slotQ[4] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
        float rel[9];
        warp_turn(s.orientation, slotQ, rel);  // the slot's eye frame -> frame N's
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hrel0 : r == 1 ? c.hrel1 : c.hrel2;
            row[0] = rel[r * 3], row[1] = rel[r * 3 + 1], row[2] = rel[r * 3 + 2];
        }
        float n[9];
        warp_quat_matrix(s.orientation, n);
        const float d[3] = {p.position.x - s.position[0], p.position.y - s.position[1], p.position.z - s.position[2]};
        for (int r = 0; r < 3; ++r)  // frame N's eye frame: its matrix's transpose
            c.head[r] = n[0 * 3 + r] * d[0] + n[1 * 3 + r] * d[1] + n[2 * 3 + r] * d[2];
        c.head[3] = 1;
        const float trace = rel[0] + rel[4] + rel[8];
        const double turnDeg = std::acos(std::clamp((trace - 1.0) / 2.0, -1.0, 1.0)) * 57.29577951308232;
        fg.current.turnDeg = std::max(fg.current.turnDeg, static_cast<float>(turnDeg));
        fg.current.moveMm = std::max(fg.current.moveMm, static_cast<float>(1000.0 * std::sqrt(
                                                            static_cast<double>(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]))));
        fg.headTurnSum += turnDeg;
        fg.headTurnMax = std::max(fg.headTurnMax, turnDeg);
        fg.headMoveSum += 1000.0 * std::sqrt(static_cast<double>(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
        ++fg.headSlots;
    }
    // The game's UI: its mask's pixels kept from the real frame.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uiSrv;
    if (s.uiMask)
        uiSrv = cached_srv(device, s.uiMask.Get(), DXGI_FORMAT_R8_UNORM);
    if (uiSrv) {
        c.ui[0] = 1;
        std::memcpy(c.uiOuter, s.uiOuter, sizeof(c.uiOuter));
        std::memcpy(c.uiFocus, s.uiFocus, sizeof(c.uiFocus));
        ++w.uiMasked;
    }
    c.ui[1] = fg.cover ? 1.0f : 0.0f;
    // The reactive mask (particles kept where frame N drew them): the outer view's, and the focus view's in its box.
    const bool focusReactive = focus && s.focusReactive;
    if (s.reactive || focusReactive) {
        c.react[0] = s.reactive ? 1.0f : 0.0f;
        c.react[1] = focusReactive ? 1.0f : 0.0f;
        c.react[2] = warpSettings.reactiveThreshold;
        c.react[3] = static_cast<float>(reactive_bits());  // -1 the threshold, 0 off, 1-255 its flags (ini, mod, core)
        c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
        ++w.reactiveEyes;
        w.focusReactiveEyes += focusReactive ? 1 : 0;
        if (s.reactive)
            reactive_probe(device, context, e, s.reactive.Get());
    }
    // The glass mask (the scene before and after its translucent layers): the outer view's, and the focus view's in its box.
    const bool outerGlass = s.glassOpaque && s.glassComposed, focusGlass = focus && s.focusGlassOpaque && s.focusGlassComposed;
    if (outerGlass || focusGlass) {
        c.glass[0] = outerGlass ? 1.0f : 0.0f;
        c.glass[1] = focusGlass ? 1.0f : 0.0f;
        c.glass[2] = warpSettings.glassThreshold;
        c.glass[3] = static_cast<float>(warp_glass_mode_run(warpSettings.glassMode));
        c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
        ++w.glassEyes;
        w.focusGlassEyes += focusGlass ? 1 : 0;
    }
    context->UpdateSubresource(w.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{static_cast<float>(x), static_cast<float>(y), static_cast<float>(s.dstW),
                            static_cast<float>(s.dstH), 0, 1};
    context->RSSetViewports(1, &vp);
    ID3D11UnorderedAccessView* uavs[1] = {w.countsUav.Get()};
    context->OMSetRenderTargetsAndUnorderedAccessViews(1, rtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
    ID3D11ShaderResourceView* in[13] = {colour.Get(), w.pushSrv[e].Get(), s.depth.Get(),
                                        focus ? w.pushSrv[2 + e].Get() : nullptr, focus ? s.focusDepth.Get() : nullptr,
                                        histSrv, uiSrv.Get(), s.reactive.Get(), focusReactive ? s.focusReactive.Get() : nullptr,
                                        outerGlass ? s.glassOpaque.Get() : nullptr, outerGlass ? s.glassComposed.Get() : nullptr,
                                        focusGlass ? s.focusGlassOpaque.Get() : nullptr,
                                        focusGlass ? s.focusGlassComposed.Get() : nullptr};
    context->PSSetShaderResources(0, 13, in);
    context->PSSetShader(w.ps.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none[13] = {};
    context->PSSetShaderResources(0, 13, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    cost_mark(kCostWarp);
    // The glitch capture's diagnostic images over its crop (the game's vectors, head_vector, the push, the path map):
    // the focus view's pass with its own head and scale (the warp's constants with the focus view's head_vector terms).
    if (warpSettings.capture) {
        WarpConstants dc = c;
        if (focus) {
            headConstants(dc, focusHead, s.focusTan, s.focusVecW, s.focusVecH, s.focusTexW, s.focusTexH, s.jitter[2],
                          s.jitter[3]);
            dc.misc[0] = s.focusScale[0];
            dc.misc[1] = s.focusScale[1];
        }
        diag_slot(device, context, s, c, focus ? &dc : nullptr, in);
        cost_mark(kCostCapture);
    }
    ++w.warped;
    const_cast<KeptFrame::Source&>(s).headed = c.head[3] > 0;
    ++fg.current.eyes;
    fg.current.genIndex = std::max(v4d3d11_out_index(target), framegen_d3d12_out_index(target));
    fg.current.frameIndex = std::max(v4d3d11_out_index(s.image.Get()), framegen_d3d12_out_index(s.image.Get()));
    fg.current.focusOwn += focus ? 1 : 0;
    fg.current.uiMask += uiSrv ? 1 : 0;
    fg.current.reactive += c.react[0] > 0 || c.react[1] > 0 || c.glass[0] > 0 || c.glass[1] > 0 ? 1 : 0;
    fg.current.colourCheck += histSrv ? 1 : 0;
    fg.current.headed += c.head[3] > 0 ? 1 : 0;
    // Frame N's luma kept for the next real frame's check, once (its first warp), in the slot the check didn't read.
    bool kept = false;
    for (const WarpPass::Luma& l : w.luma[e])
        kept = kept || (l.texture && l.time == fg.realTime && l.w == lumaW && l.h == lumaH);
    if (!kept && fg.realTime > 0) {
        WarpPass::Luma& l = w.luma[e][before == 0 ? 1 : 0];
        if (luma_texture(device, l, lumaW, lumaH)) {
            const D3D11_VIEWPORT lv{0, 0, static_cast<float>(lumaW), static_cast<float>(lumaH), 0, 1};
            context->RSSetViewports(1, &lv);
            context->OMSetRenderTargets(1, l.rtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* lin[1] = {colour.Get()};
            context->PSSetShaderResources(0, 1, lin);
            context->PSSetShader(w.lumaPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* lnone[1] = {};
            context->PSSetShaderResources(0, 1, lnone);
            context->OMSetRenderTargets(0, nullptr, nullptr);
            l.time = fg.realTime;
            std::memcpy(l.orientation, s.orientation, sizeof(l.orientation));
        }
        cost_mark(kCostLuma);
    }
    if (warpSettings.capture) {
        snap_slot(device, context, s, c, colour.Get(), target, format, x, y);
        cost_mark(kCostCapture);
    }
    return true;
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
