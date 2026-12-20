// Assetto Corsa's mod, 0.9.5: the focus mask's Direct3D part (mod_mask_logic.h says what it does), header-only so
// tests/ac_mask_test.cpp draws it on WARP. Built with the SDK alone. Every call is made on the game's immediate context
// from inside an observer (the core passes those straight to D3D11) and puts back exactly the state it changed.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mod_mask_logic.h"

namespace acmod {

class MaskDraw {
public:
    MaskDraw() = default;
    MaskDraw(const MaskDraw&) = delete;
    MaskDraw& operator=(const MaskDraw&) = delete;
    ~MaskDraw() { release(); }

    // The shaders and states, once per device. False: they couldn't be made (the mask off for the session).
    bool tools(ID3D11Device* device) {
        if (vs_)
            return true;
        if (failed_ || !device)
            return false;
        static const char kSource[] = R"(
float4 VS(float2 p : POSITION) : SV_Position { return float4(p, 0.5, 1); }
Texture2DMS<float> depth : register(t0);
cbuffer K : register(b0) { int4 rect; int4 grid; float4 v; };
RWTexture2D<uint2> cells : register(u0);
[numthreads(8, 8, 1)]
void Count(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.y || id.y >= (uint)grid.z) return;
    int2 p0 = rect.xy + int2(id.xy) * grid.x;
    uint n = 0, all = 0;
    for (int y = 0; y < grid.x; ++y)
        for (int x = 0; x < grid.x; ++x) {
            int2 p = p0 + int2(x, y);
            if (p.x < rect.x + rect.z && p.y < rect.y + rect.w) {
                ++all;
                n += depth.Load(p, 0) == v.x ? 1 : 0;
            }
        }
    cells[id.xy] = uint2(n, all);
}
)";
        ID3DBlob* vsCode = nullptr;
        ID3DBlob* csCode = nullptr;
        ID3DBlob* errors = nullptr;
        bool ok = SUCCEEDED(D3DCompile(kSource, sizeof(kSource) - 1, "ac_mask", nullptr, nullptr, "VS", "vs_4_0", 0, 0,
                                       &vsCode, &errors));
        drop(errors);
        ok = ok && SUCCEEDED(D3DCompile(kSource, sizeof(kSource) - 1, "ac_mask", nullptr, nullptr, "Count", "cs_5_0", 0, 0,
                                        &csCode, &errors));
        drop(errors);
        const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
                                                  D3D11_INPUT_PER_VERTEX_DATA, 0};
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = TRUE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        rs.ScissorEnable = TRUE;  // the focus viewport's pixels only, whatever the viewport lets through
        const D3D11_BUFFER_DESC cb = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && SUCCEEDED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs_)) &&
             SUCCEEDED(device->CreateInputLayout(&element, 1, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout_)) &&
             SUCCEEDED(device->CreateDepthStencilState(&ds, &depth_)) && SUCCEEDED(device->CreateRasterizerState(&rs, &raster_)) &&
             (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
              (SUCCEEDED(device->CreateComputeShader(csCode->GetBufferPointer(), csCode->GetBufferSize(), nullptr, &cs_)) &&
               SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cb_))));
        drop(vsCode);
        drop(csCode);
        if (!ok) {
            release();
            failed_ = true;
        }
        device_ = ok ? device : nullptr;
        return ok;
    }
    bool failed() const { return failed_; }

    // The mesh (x, y per vertex) into the vertex buffer. False: none, or it couldn't be made.
    bool upload(ID3D11DeviceContext* context, const std::vector<float>& mesh) {
        vertices_ = 0;
        if (!device_ || mesh.size() < 6)
            return false;
        const UINT bytes = static_cast<UINT>(mesh.size() * sizeof(float));
        if (!vb_ || vbBytes_ < bytes) {
            drop(vb_);
            const D3D11_BUFFER_DESC bd = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &vb_)))
                return false;
            vbBytes_ = bytes;
        }
        const D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
        context->UpdateSubresource(vb_, 0, &box, mesh.data(), 0, 0);
        vertices_ = static_cast<UINT>(mesh.size() / 2);
        return true;
    }
    UINT vertices() const { return vertices_; }

    // The mesh's depth (0: the nearest) into `dsv` over the focus viewport `fv` (x, y, w, h) and its scissor `r` (left,
    // top, right, bottom), depth only; the context's state as it was afterwards.
    bool draw(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, const float (&fv)[4], const long (&r)[4]) {
        if (!vs_ || !vb_ || !vertices_ || !dsv)
            return false;
        Saved s;
        save(c, s);
        const UINT stride = 2 * sizeof(float), offset = 0;
        c->IASetInputLayout(layout_);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->IASetVertexBuffers(0, 1, &vb_, &stride, &offset);
        c->VSSetShader(vs_, nullptr, 0);
        c->HSSetShader(nullptr, nullptr, 0);
        c->DSSetShader(nullptr, nullptr, 0);
        c->GSSetShader(nullptr, nullptr, 0);
        c->PSSetShader(nullptr, nullptr, 0);  // depth only
        c->RSSetState(raster_);
        const D3D11_VIEWPORT vp = {fv[0], fv[1], fv[2], fv[3], 0.0f, 0.0f};
        c->RSSetViewports(1, &vp);
        const D3D11_RECT rect = {r[0], r[1], r[2], r[3]};
        c->RSSetScissorRects(1, &rect);
        c->OMSetRenderTargets(0, nullptr, dsv);
        c->OMSetDepthStencilState(depth_, 0);
        const float factor[4] = {};
        c->OMSetBlendState(nullptr, factor, 0xffffffffu);  // every sample written
        c->Draw(vertices_, 0);
        restore(c, s);
        return true;
    }

    // The check's read: over the focus viewport `fv` of the multisampled depth `depth` (sample 0), per cell of `cell`
    // texels, its texels holding the mask's depth and its texels, copied into a staging texture of its own (returned,
    // null: none). The compute state as it was afterwards.
    ID3D11Texture2D* count(ID3D11DeviceContext* c, ID3D11ShaderResourceView* depth, const float (&fv)[4], uint32_t cell,
                           MaskCells& shape) {
        if (!cs_ || !cb_ || !depth || cell == 0)
            return nullptr;
        const uint32_t fw = static_cast<uint32_t>(fv[2] + 0.5f), fh = static_cast<uint32_t>(fv[3] + 0.5f);
        const uint32_t gw = (fw + cell - 1) / cell, gh = (fh + cell - 1) / cell;
        if (!gw || !gh)
            return nullptr;
        D3D11_TEXTURE2D_DESC td = {gw, gh, 1, 1, DXGI_FORMAT_R32G32_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        ID3D11Texture2D* out = nullptr;
        ID3D11Texture2D* staging = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        bool ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &out)) &&
                  SUCCEEDED(device_->CreateUnorderedAccessView(out, nullptr, &uav));
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ok = ok && SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &staging));
        if (ok) {
            const int32_t k[12] = {static_cast<int32_t>(fv[0]), static_cast<int32_t>(fv[1]), static_cast<int32_t>(fw),
                                   static_cast<int32_t>(fh), static_cast<int32_t>(cell), static_cast<int32_t>(gw),
                                   static_cast<int32_t>(gh), 0, 0, 0, 0, 0};  // v.x 0.0f: the mask's depth
            ID3D11ComputeShader* oldCs = nullptr;
            ID3D11ClassInstance* oldInst[16] = {};
            UINT nInst = 16;
            c->CSGetShader(&oldCs, oldInst, &nInst);
            ID3D11Buffer* oldCb = nullptr;
            c->CSGetConstantBuffers(0, 1, &oldCb);
            ID3D11ShaderResourceView* oldSrv = nullptr;
            c->CSGetShaderResources(0, 1, &oldSrv);
            ID3D11UnorderedAccessView* oldUav = nullptr;
            c->CSGetUnorderedAccessViews(0, 1, &oldUav);
            // The depth may still be bound as the pass's target (D3D11 would then null the read): the output merger's
            // targets off around the dispatch, put back after it.
            ID3D11RenderTargetView* oldRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
            ID3D11DepthStencilView* oldDsv = nullptr;
            ID3D11UnorderedAccessView* oldOmUavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
            c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtvs, &oldDsv);
            c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT,
                                                         oldOmUavs);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            c->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
            c->CSSetShader(cs_, nullptr, 0);
            c->CSSetConstantBuffers(0, 1, &cb_);
            c->CSSetShaderResources(0, 1, &depth);
            c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            c->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);
            const UINT keep = static_cast<UINT>(-1);  // (initial counts: kept)
            c->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
            c->CSSetShaderResources(0, 1, &oldSrv);
            c->CSSetConstantBuffers(0, 1, &oldCb);
            c->CSSetShader(oldCs, oldInst, nInst);
            UINT nRtv = 0;
            for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
                if (oldRtvs[i])
                    nRtv = i + 1;
            put_targets(c, nRtv, oldRtvs, oldDsv, oldOmUavs);
            for (ID3D11RenderTargetView*& v : oldRtvs)
                drop(v);
            for (ID3D11UnorderedAccessView*& v : oldOmUavs) drop(v);
            drop(oldDsv);
            drop(oldCs);
            for (UINT i = 0; i < nInst && i < 16; ++i)
                drop(oldInst[i]);
            drop(oldCb);
            drop(oldSrv);
            drop(oldUav);
            c->CopyResource(staging, out);
            shape.gw = gw;
            shape.gh = gh;
            shape.cell = cell;
            shape.fw = fw;
            shape.fh = fh;
        } else {
            drop(staging);
        }
        drop(uav);
        drop(out);
        return staging;
    }
    // A read back, never waiting (`wait` only in tests): true with the cells filled (and the staging released), false
    // while the GPU isn't done.
    static bool read(ID3D11DeviceContext* c, ID3D11Texture2D*& staging, MaskCells& r, bool wait = false) {
        if (!staging)
            return false;
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        r.masked.assign(static_cast<size_t>(r.gw) * r.gh, 0);
        r.texels.assign(static_cast<size_t>(r.gw) * r.gh, 0);
        if (SUCCEEDED(hr) && m.pData) {
            for (uint32_t y = 0; y < r.gh; ++y) {
                const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
                for (uint32_t x = 0; x < r.gw; ++x) {
                    r.masked[static_cast<size_t>(y) * r.gw + x] = row[2 * x];
                    r.texels[static_cast<size_t>(y) * r.gw + x] = row[2 * x + 1];
                }
            }
            c->Unmap(staging, 0);
        } else {
            r.gw = r.gh = 0;  // (couldn't be read: judged as nothing)
        }
        drop(staging);
        return true;
    }

    void release() {
        drop(vs_);
        drop(layout_);
        drop(depth_);
        drop(raster_);
        drop(cs_);
        drop(cb_);
        drop(vb_);
        vbBytes_ = 0;
        vertices_ = 0;
        device_ = nullptr;
        failed_ = false;
    }

private:
    template <class T> static void drop(T*& p) {
        if (p)
            p->Release();
        p = nullptr;
    }
    // The game's targets put back with the UAVs it had bound beside them (0.9.17: OMSetRenderTargets alone unbinds
    // those, for the rest of the game's pass); their counters kept.
    static void put_targets(ID3D11DeviceContext* c, UINT nRtv, ID3D11RenderTargetView* const* rtvs,
                            ID3D11DepthStencilView* dsv, ID3D11UnorderedAccessView* const* uavs) {
        UINT first = D3D11_PS_CS_UAV_REGISTER_COUNT, end = 0;
        for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i)
            if (uavs[i]) {
                first = i < first ? i : first;
                end = i + 1;
            }
        if (first == D3D11_PS_CS_UAV_REGISTER_COUNT) {
            c->OMSetRenderTargets(nRtv, rtvs, dsv);
            return;
        }
        UINT keep[D3D11_PS_CS_UAV_REGISTER_COUNT];
        for (UINT& k : keep) k = static_cast<UINT>(-1);
        c->OMSetRenderTargetsAndUnorderedAccessViews(nRtv, rtvs, dsv, first, end - first, uavs + first, keep);
    }
    // Everything draw() sets, as the game had it.
    struct Saved {
        ID3D11InputLayout* layout = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11Buffer* vb = nullptr;
        UINT stride = 0, offset = 0;
        ID3D11VertexShader* vs = nullptr;
        ID3D11HullShader* hs = nullptr;
        ID3D11DomainShader* ds = nullptr;
        ID3D11GeometryShader* gs = nullptr;
        ID3D11PixelShader* ps = nullptr;
        ID3D11ClassInstance* inst[5][16] = {};
        UINT nInst[5] = {};
        ID3D11RasterizerState* raster = nullptr;
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nRects = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};  // (0.9.17: the output merger's UAVs)
        ID3D11DepthStencilState* depth = nullptr;
        UINT stencilRef = 0;
        ID3D11BlendState* blend = nullptr;
        float factor[4] = {};
        UINT sampleMask = 0;
    };
    static void save(ID3D11DeviceContext* c, Saved& s) {
        c->IAGetInputLayout(&s.layout);
        c->IAGetPrimitiveTopology(&s.topology);
        c->IAGetVertexBuffers(0, 1, &s.vb, &s.stride, &s.offset);
        for (UINT& n : s.nInst)
            n = 16;
        c->VSGetShader(&s.vs, s.inst[0], &s.nInst[0]);
        c->HSGetShader(&s.hs, s.inst[1], &s.nInst[1]);
        c->DSGetShader(&s.ds, s.inst[2], &s.nInst[2]);
        c->GSGetShader(&s.gs, s.inst[3], &s.nInst[3]);
        c->PSGetShader(&s.ps, s.inst[4], &s.nInst[4]);
        c->RSGetState(&s.raster);
        c->RSGetViewports(&s.nVps, s.vps);
        c->RSGetScissorRects(&s.nRects, s.rects);
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.rtvs, &s.dsv);
        c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, s.uavs);
        c->OMGetDepthStencilState(&s.depth, &s.stencilRef);
        c->OMGetBlendState(&s.blend, s.factor, &s.sampleMask);
    }
    static void restore(ID3D11DeviceContext* c, Saved& s) {
        c->IASetInputLayout(s.layout);
        c->IASetPrimitiveTopology(s.topology);
        c->IASetVertexBuffers(0, 1, &s.vb, &s.stride, &s.offset);
        c->VSSetShader(s.vs, s.inst[0], s.nInst[0]);
        c->HSSetShader(s.hs, s.inst[1], s.nInst[1]);
        c->DSSetShader(s.ds, s.inst[2], s.nInst[2]);
        c->GSSetShader(s.gs, s.inst[3], s.nInst[3]);
        c->PSSetShader(s.ps, s.inst[4], s.nInst[4]);
        c->RSSetState(s.raster);
        c->RSSetViewports(s.nVps, s.vps);
        c->RSSetScissorRects(s.nRects, s.rects);
        UINT nRtv = 0;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            if (s.rtvs[i])
                nRtv = i + 1;
        put_targets(c, nRtv, s.rtvs, s.dsv, s.uavs);
        c->OMSetDepthStencilState(s.depth, s.stencilRef);
        c->OMSetBlendState(s.blend, s.factor, s.sampleMask);
        drop(s.layout);
        drop(s.vb);
        drop(s.vs);
        drop(s.hs);
        drop(s.ds);
        drop(s.gs);
        drop(s.ps);
        for (int k = 0; k < 5; ++k)
            for (UINT i = 0; i < s.nInst[k] && i < 16; ++i)
                drop(s.inst[k][i]);
        drop(s.raster);
        for (ID3D11RenderTargetView*& r : s.rtvs)
            drop(r);
        for (ID3D11UnorderedAccessView*& u : s.uavs) drop(u);
        drop(s.dsv);
        drop(s.depth);
        drop(s.blend);
    }

    ID3D11Device* device_ = nullptr;  // (not held: the session's, W0's reference)
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11InputLayout* layout_ = nullptr;
    ID3D11DepthStencilState* depth_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11Buffer* vb_ = nullptr;
    UINT vbBytes_ = 0, vertices_ = 0;
    bool failed_ = false;
};

}  // namespace acmod
