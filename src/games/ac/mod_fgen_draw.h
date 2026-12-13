// Assetto Corsa's mod, 0.9.7: frame generation's inputs, the Direct3D part (mod_fgen_logic.h says what they are),
// header-only so tests/ac_framegen_test.cpp draws it on WARP. Built with the SDK alone. Every call is made on the game's
// immediate context from inside an observer (the core passes those straight to D3D11) and puts back the state it
// changed: the input assembler's layout and topology, the five draw stages' shaders (with their class instances), the
// pixel shader's resource 0, the rasterizer state, viewports and scissors, the output merger's targets, depth and UAVs,
// depth-stencil and blend state, the predicate; for the check's dispatch the compute shader, its constant buffer 0,
// resources 0-3, UAV 0 and sampler 0.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "mod_fgen_logic.h"

namespace acmod {

class FgenDraw {
  public:
    FgenDraw() = default;
    FgenDraw(const FgenDraw&) = delete;
    FgenDraw& operator=(const FgenDraw&) = delete;
    ~FgenDraw() { release(); }

    // The shaders and states, once per device. False: they couldn't be made (frame generation's inputs off).
    bool tools(ID3D11Device* device) {
        if (vs_)
            return true;
        if (failed_ || !device)
            return false;
        static const char kVs[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
})";
        // Sample 0 of the eye's multisampled depth, texel for texel (the target's pixels are the source's).
        static const char kDepth[] = R"(
Texture2DMS<float> msDepth : register(t0);
float PS(float4 p : SV_Position) : SV_Target { return msDepth.Load(int2(p.xy), 0); })";
        // Sample 0 of the eye's multisampled scene colour as luminance (the check's frame before).
        static const char kLuma[] = R"(
Texture2DMS<float4> msColour : register(t0);
float PS(float4 p : SV_Position) : SV_Target { return dot(msColour.Load(int2(p.xy), 0).rgb, float3(0.2126, 0.7152, 0.0722)); })";
        // The check: at each grid texel this frame's luminance and its 3x3 contrast, the frame before's fetched through
        // the vector and at the texel itself, the raw depth, the vector, and whether it stays on the eye.
        static const char kFit[] = R"(
cbuffer K : register(b0) { int4 grid; int4 step; };  // gx, gy, x0, y0; sx, sy, W, H
Texture2DMS<float4> now : register(t0);
Texture2D<float> before : register(t1);
Texture2D<float2> motion : register(t2);
Texture2D<float> depth : register(t3);
SamplerState lin : register(s0);
RWTexture2D<float4> outTex : register(u0);
float luma(int2 q) { return dot(now.Load(q, 0).rgb, float3(0.2126, 0.7152, 0.0722)); }
[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.x || id.y >= (uint)grid.y) return;
    int2 p = grid.zw + int2(id.xy) * step.xy;
    float l = luma(p), lo = l, hi = l;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            float v = luma(clamp(p + int2(dx, dy), int2(0, 0), step.zw - 1));
            lo = min(lo, v);
            hi = max(hi, v);
        }
    float2 v = motion.Load(int3(p, 0));
    float2 at = float2(p) + 0.5 + v;
    bool inside = all(at >= 0.5) && all(at <= float2(step.zw) - 0.5);
    float lv = before.SampleLevel(lin, at / float2(step.zw), 0);
    float lz = before.Load(int3(p, 0));
    outTex[int2(id.x * 2, id.y)] = float4(l, lv, lz, hi - lo);
    outTex[int2(id.x * 2 + 1, id.y)] = float4(depth.Load(int3(p, 0)), v, inside ? 1 : 0);
})";
        std::vector<uint8_t> vs, depthPs, lumaPs, fit;
        bool ok = compile(kVs, sizeof(kVs) - 1, "VS", "vs_5_0", vs) &&
                  compile(kDepth, sizeof(kDepth) - 1, "PS", "ps_5_0", depthPs) &&
                  compile(kLuma, sizeof(kLuma) - 1, "PS", "ps_5_0", lumaPs) &&
                  compile(kFit, sizeof(kFit) - 1, "CS", "cs_5_0", fit);
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        D3D11_DEPTH_STENCIL_DESC ds{};  // (no depth test, nothing written: no depth target is bound anyway)
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        const D3D11_BUFFER_DESC cb = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && SUCCEEDED(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &vs_)) &&
             SUCCEEDED(device->CreatePixelShader(depthPs.data(), depthPs.size(), nullptr, &depthPs_)) &&
             SUCCEEDED(device->CreatePixelShader(lumaPs.data(), lumaPs.size(), nullptr, &lumaPs_)) &&
             SUCCEEDED(device->CreateRasterizerState(&rs, &raster_)) &&
             SUCCEEDED(device->CreateDepthStencilState(&ds, &depth_)) &&
             (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
              (SUCCEEDED(device->CreateComputeShader(fit.data(), fit.size(), nullptr, &fitCs_)) &&
               SUCCEEDED(device->CreateSamplerState(&sd, &sampler_)) &&
               SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cb_))));
        if (!ok) {
            release();
            failed_ = true;
        }
        device_ = ok ? device : nullptr;
        return ok;
    }
    bool failed() const { return failed_; }
    bool can_check() const { return fitCs_ != nullptr; }

    // Sample 0 of `msDepth` (a multisampled depth's shader view) into `target` over each rect (x, y, w, h: the same
    // texels in both), as R32_FLOAT. The context's state as it was afterwards.
    bool depth_copy(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msDepth, ID3D11RenderTargetView* target,
                    const int32_t (*rects)[4], uint32_t n) {
        return copy(c, depthPs_, msDepth, target, rects, n);
    }
    // Sample 0 of `msColour` as luminance into `target` (R16_FLOAT or R32_FLOAT) over `rect`.
    bool luma_copy(ID3D11DeviceContext* c, ID3D11ShaderResourceView* msColour, ID3D11RenderTargetView* target,
                   const int32_t (&rect)[4]) {
        return copy(c, lumaPs_, msColour, target, &rect, 1);
    }

    // The check's grid: `gx` x `gy` texels from (x0, y0) every (sx, sy) on an eye of w x h. `now` the eye's multisampled
    // scene colour, `before` the frame before's luminance (luma_copy), `motion` and `depth` the vectors made for this
    // frame (R16G16_FLOAT, R32_FLOAT at the eye's 0, 0). Copied into a staging texture of its own (returned, or null):
    // two RGBA32F texels a grid texel (read()).
    ID3D11Texture2D* fit(ID3D11DeviceContext* c, ID3D11ShaderResourceView* now, ID3D11ShaderResourceView* before,
                         ID3D11ShaderResourceView* motion, ID3D11ShaderResourceView* depth, uint32_t gx, uint32_t gy,
                         uint32_t x0, uint32_t y0, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
        if (!fitCs_ || !now || !before || !motion || !depth || !gx || !gy)
            return nullptr;
        D3D11_TEXTURE2D_DESC td = {
            2 * gx, gy, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS,
            0,      0};
        if (!out_ || outW_ != gx || outH_ != gy) {
            drop(outUav_);
            drop(out_);
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &out_)) ||
                FAILED(device_->CreateUnorderedAccessView(out_, nullptr, &outUav_))) {
                drop(outUav_);
                drop(out_);
                return nullptr;
            }
            outW_ = gx;
            outH_ = gy;
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging)))
            return nullptr;
        const int32_t k[8] = {static_cast<int32_t>(gx), static_cast<int32_t>(gy), static_cast<int32_t>(x0),
                              static_cast<int32_t>(y0), static_cast<int32_t>(sx), static_cast<int32_t>(sy),
                              static_cast<int32_t>(w),  static_cast<int32_t>(h)};
        ID3D11ComputeShader* oldCs = nullptr;
        ID3D11ClassInstance* oldInst[16] = {};
        UINT nInst = 16;
        c->CSGetShader(&oldCs, oldInst, &nInst);
        ID3D11Buffer* oldCb = nullptr;
        c->CSGetConstantBuffers(0, 1, &oldCb);
        ID3D11ShaderResourceView* oldSrv[4] = {};
        c->CSGetShaderResources(0, 4, oldSrv);
        ID3D11UnorderedAccessView* oldUav = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &oldUav);
        ID3D11SamplerState* oldSampler = nullptr;
        c->CSGetSamplers(0, 1, &oldSampler);
        Om om;
        save_om(c, om);
        c->OMSetRenderTargets(0, nullptr, nullptr);  // (a source still bound as a target would read as nothing)
        c->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
        c->CSSetShader(fitCs_, nullptr, 0);
        c->CSSetConstantBuffers(0, 1, &cb_);
        ID3D11ShaderResourceView* in[4] = {now, before, motion, depth};
        c->CSSetShaderResources(0, 4, in);
        c->CSSetUnorderedAccessViews(0, 1, &outUav_, nullptr);
        c->CSSetSamplers(0, 1, &sampler_);
        c->Dispatch((gx + 7) / 8, (gy + 7) / 8, 1);
        const UINT keep = static_cast<UINT>(-1);
        c->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
        c->CSSetShaderResources(0, 4, oldSrv);
        c->CSSetConstantBuffers(0, 1, &oldCb);
        c->CSSetSamplers(0, 1, &oldSampler);
        c->CSSetShader(oldCs, oldInst, nInst);
        restore_om(c, om);
        drop(oldCs);
        for (UINT i = 0; i < nInst && i < 16; ++i)
            drop(oldInst[i]);
        drop(oldCb);
        for (ID3D11ShaderResourceView*& v : oldSrv)
            drop(v);
        drop(oldUav);
        drop(oldSampler);
        c->CopyResource(staging, out_);
        return staging;
    }
    // A check's read back, never waiting (`wait` only in tests): true with `out` filled (staging released), false while
    // the GPU isn't done. The texels' places from the same grid.
    static bool read(ID3D11DeviceContext* c, ID3D11Texture2D*& staging, uint32_t gx, uint32_t gy, uint32_t x0,
                     uint32_t y0, uint32_t sx, uint32_t sy, std::vector<FgenSample>& out, bool wait = false,
                     HRESULT* result = nullptr) {
        if (!staging)
            return false;
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (result)
            *result = hr;
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        out.clear();
        if (SUCCEEDED(hr) && m.pData) {
            out.reserve(static_cast<size_t>(gx) * gy);
            for (uint32_t y = 0; y < gy; ++y) {
                const auto* row = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
                for (uint32_t x = 0; x < gx; ++x) {
                    const float* a = row + 8 * x;
                    FgenSample s;
                    s.lNow = a[0];
                    s.lVec = a[1];
                    s.lZero = a[2];
                    s.contrast = a[3];
                    s.depth = a[4];
                    s.vx = a[5];
                    s.vy = a[6];
                    s.inside = a[7] > 0.5f;
                    s.px = x0 + x * sx;
                    s.py = y0 + y * sy;
                    out.push_back(s);
                }
            }
            c->Unmap(staging, 0);
        }
        drop(staging);
        return true;
    }

    void release() {
        drop(vs_);
        drop(depthPs_);
        drop(lumaPs_);
        drop(fitCs_);
        drop(raster_);
        drop(depth_);
        drop(sampler_);
        drop(cb_);
        drop(outUav_);
        drop(out_);
        outW_ = outH_ = 0;
        device_ = nullptr;
        failed_ = false;
    }

    template <class T>
    static void drop(T*& p) {
        if (p)
            p->Release();
        p = nullptr;
    }

  private:
    static bool compile(const char* source, size_t size, const char* entry, const char* profile,
                        std::vector<uint8_t>& out) {
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        const bool ok = SUCCEEDED(D3DCompile(source, size, "ac_fgen", nullptr, nullptr, entry, profile,
                                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)) &&
                        code;
        if (ok) {
            const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
            out.assign(b, b + code->GetBufferSize());
        }
        drop(code);
        drop(errors);
        return ok;
    }

    // The output merger: targets, depth, UAVs (slots 0-7), as the game had them.
    struct Om {
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    };
    static void save_om(ID3D11DeviceContext* c, Om& o) {
        c->OMGetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, o.rtvs, &o.dsv, 0,
                                                     D3D11_PS_CS_UAV_REGISTER_COUNT, o.uavs);
    }
    static void restore_om(ID3D11DeviceContext* c, Om& o) {
        UINT nRtv = 0, first = D3D11_PS_CS_UAV_REGISTER_COUNT, last = 0;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (o.rtvs[i])
                nRtv = i + 1;
        for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i)
            if (o.uavs[i]) {
                first = std::min(first, i);
                last = i + 1;
            }
        if (first < last && first >= nRtv) {
            const UINT keep[D3D11_PS_CS_UAV_REGISTER_COUNT] = {
                static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1),
                static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1), static_cast<UINT>(-1)};
            c->OMSetRenderTargetsAndUnorderedAccessViews(nRtv, o.rtvs, o.dsv, first, last - first, o.uavs + first,
                                                         keep);
        } else {
            c->OMSetRenderTargets(nRtv, o.rtvs, o.dsv);
        }
        for (ID3D11RenderTargetView*& r : o.rtvs)
            drop(r);
        drop(o.dsv);
        for (ID3D11UnorderedAccessView*& u : o.uavs)
            drop(u);
    }

    // A full-screen pixel shader `ps` reading `src` at t0 into `target` over each rect (its viewport: the same texels).
    bool copy(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ShaderResourceView* src,
              ID3D11RenderTargetView* target, const int32_t (*rects)[4], uint32_t n) {
        if (!vs_ || !ps || !src || !target || !rects || !n)
            return false;
        Saved s;
        save(c, s);
        c->IASetInputLayout(nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs_, nullptr, 0);
        c->HSSetShader(nullptr, nullptr, 0);
        c->DSSetShader(nullptr, nullptr, 0);
        c->GSSetShader(nullptr, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->RSSetState(raster_);
        c->SetPredication(nullptr, FALSE);
        c->OMSetRenderTargets(1, &target, nullptr);  // (first: the source may have been bound as the game's target)
        c->PSSetShaderResources(0, 1, &src);
        c->OMSetDepthStencilState(depth_, 0);
        const float factor[4] = {};
        c->OMSetBlendState(nullptr, factor, 0xffffffffu);
        for (uint32_t i = 0; i < n; ++i) {
            const int32_t* r = rects[i];
            if (r[2] <= 0 || r[3] <= 0)
                continue;
            const D3D11_VIEWPORT vp = {static_cast<float>(r[0]),
                                       static_cast<float>(r[1]),
                                       static_cast<float>(r[2]),
                                       static_cast<float>(r[3]),
                                       0.0f,
                                       1.0f};
            c->RSSetViewports(1, &vp);
            c->Draw(3, 0);
        }
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
        restore(c, s);
        return true;
    }

    struct Saved {
        ID3D11InputLayout* layout = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11VertexShader* vs = nullptr;
        ID3D11HullShader* hs = nullptr;
        ID3D11DomainShader* ds = nullptr;
        ID3D11GeometryShader* gs = nullptr;
        ID3D11PixelShader* ps = nullptr;
        ID3D11ClassInstance* inst[5][16] = {};
        UINT nInst[5] = {};
        ID3D11ShaderResourceView* psSrv = nullptr;
        ID3D11RasterizerState* raster = nullptr;
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nRects = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        Om om;
        ID3D11DepthStencilState* depth = nullptr;
        UINT stencilRef = 0;
        ID3D11BlendState* blend = nullptr;
        float factor[4] = {};
        UINT sampleMask = 0;
        ID3D11Predicate* predicate = nullptr;
        BOOL predicateValue = FALSE;
    };
    static void save(ID3D11DeviceContext* c, Saved& s) {
        c->IAGetInputLayout(&s.layout);
        c->IAGetPrimitiveTopology(&s.topology);
        for (UINT& n : s.nInst)
            n = 16;
        c->VSGetShader(&s.vs, s.inst[0], &s.nInst[0]);
        c->HSGetShader(&s.hs, s.inst[1], &s.nInst[1]);
        c->DSGetShader(&s.ds, s.inst[2], &s.nInst[2]);
        c->GSGetShader(&s.gs, s.inst[3], &s.nInst[3]);
        c->PSGetShader(&s.ps, s.inst[4], &s.nInst[4]);
        c->PSGetShaderResources(0, 1, &s.psSrv);
        c->RSGetState(&s.raster);
        c->RSGetViewports(&s.nVps, s.vps);
        c->RSGetScissorRects(&s.nRects, s.rects);
        save_om(c, s.om);
        c->OMGetDepthStencilState(&s.depth, &s.stencilRef);
        c->OMGetBlendState(&s.blend, s.factor, &s.sampleMask);
        c->GetPredication(&s.predicate, &s.predicateValue);
    }
    static void restore(ID3D11DeviceContext* c, Saved& s) {
        c->IASetInputLayout(s.layout);
        c->IASetPrimitiveTopology(s.topology);
        c->VSSetShader(s.vs, s.inst[0], s.nInst[0]);
        c->HSSetShader(s.hs, s.inst[1], s.nInst[1]);
        c->DSSetShader(s.ds, s.inst[2], s.nInst[2]);
        c->GSSetShader(s.gs, s.inst[3], s.nInst[3]);
        c->PSSetShader(s.ps, s.inst[4], s.nInst[4]);
        c->RSSetState(s.raster);
        c->RSSetViewports(s.nVps, s.vps);
        c->RSSetScissorRects(s.nRects, s.rects);
        restore_om(c, s.om);  // (before the resource: a view the game binds as both stays the game's way)
        c->PSSetShaderResources(0, 1, &s.psSrv);
        c->OMSetDepthStencilState(s.depth, s.stencilRef);
        c->OMSetBlendState(s.blend, s.factor, s.sampleMask);
        c->SetPredication(s.predicate, s.predicateValue);
        drop(s.layout);
        drop(s.vs);
        drop(s.hs);
        drop(s.ds);
        drop(s.gs);
        drop(s.ps);
        for (int k = 0; k < 5; ++k)
            for (UINT i = 0; i < s.nInst[k] && i < 16; ++i)
                drop(s.inst[k][i]);
        drop(s.psSrv);
        drop(s.raster);
        drop(s.depth);
        drop(s.blend);
        drop(s.predicate);
    }

    ID3D11Device* device_ = nullptr;  // (not held: the session's, W0's reference)
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* depthPs_ = nullptr;
    ID3D11PixelShader* lumaPs_ = nullptr;
    ID3D11ComputeShader* fitCs_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11DepthStencilState* depth_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11Texture2D* out_ = nullptr;
    ID3D11UnorderedAccessView* outUav_ = nullptr;
    uint32_t outW_ = 0, outH_ = 0;
    bool failed_ = false;
};

}  // namespace acmod
