// The immediate context's state saved and put back around our own draws and NGX's evaluations on a game's
// context (engine/dlss_views.cpp, games/acc/focus_dlaa.cpp).
#pragma once

#include <d3d11.h>

namespace simqvfr {

// The immediate context's state the module's draws and NGX's evaluation may change, read before the work and put back
// after it, call by call. (Not a context state swap, ID3D11DeviceContext1::SwapDeviceContextState: in the run of
// 2026-11-10 15:53 the multi-view pass tracker then saw each eye pass end right after its resolve and no focus view
// was made.) Everything here happens inside the caller's window, in which its hooks pass calls through.
class StateGuard {
public:
    explicit StateGuard(ID3D11DeviceContext* c) : c_(c) {
        c->IAGetInputLayout(&layout_);
        c->IAGetPrimitiveTopology(&topology_);
        c->IAGetVertexBuffers(0, kBuffers, vb_, strides_, offsets_);
        c->IAGetIndexBuffer(&ib_, &ibFormat_, &ibOffset_);
        vsInstances_ = psInstances_ = csInstances_ = kInstances;
        c->VSGetShader(&vs_, vsI_, &vsInstances_);
        c->PSGetShader(&ps_, psI_, &psInstances_);
        c->CSGetShader(&cs_, csI_, &csInstances_);
        c->GSGetShader(&gs_, nullptr, nullptr);
        c->HSGetShader(&hs_, nullptr, nullptr);
        c->DSGetShader(&ds_, nullptr, nullptr);
        c->VSGetConstantBuffers(0, kCbs, vsCb_);
        c->PSGetConstantBuffers(0, kCbs, psCb_);
        c->CSGetConstantBuffers(0, kCbs, csCb_);
        c->VSGetShaderResources(0, kSrvs, vsSrv_);
        c->PSGetShaderResources(0, kSrvs, psSrv_);
        c->CSGetShaderResources(0, kSrvs, csSrv_);
        c->VSGetSamplers(0, kSamplers, vsSamp_);
        c->PSGetSamplers(0, kSamplers, psSamp_);
        c->CSGetSamplers(0, kSamplers, csSamp_);
        c->CSGetUnorderedAccessViews(0, kUavs, csUav_);
        c->OMGetRenderTargets(kTargets, rtv_, &dsv_);
        c->OMGetBlendState(&blend_, blendFactor_, &sampleMask_);
        c->OMGetDepthStencilState(&depthState_, &stencilRef_);
        c->RSGetState(&raster_);
        viewports_ = scissors_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        c->RSGetViewports(&viewports_, vp_);
        c->RSGetScissorRects(&scissors_, sc_);
    }
    ~StateGuard() { put_back(true); }
    // The saved state bound again now and kept for the end (which binds it once more): for a caller that goes on
    // to draw with the game's own pipeline after work of its own.
    void restore_now() { put_back(false); }
    StateGuard(const StateGuard&) = delete;
    StateGuard& operator=(const StateGuard&) = delete;

private:
    void put_back(bool last) {
        ID3D11DeviceContext* c = c_;
        // Ours and NGX's inputs and outputs off first, so nothing put back meets a texture still bound the other way.
        ID3D11ShaderResourceView* noSrv[kSrvs] = {};
        ID3D11UnorderedAccessView* noUav[kUavs] = {};
        c->OMSetRenderTargets(0, nullptr, nullptr);
        c->CSSetUnorderedAccessViews(0, kUavs, noUav, nullptr);
        c->VSSetShaderResources(0, kSrvs, noSrv);
        c->PSSetShaderResources(0, kSrvs, noSrv);
        c->CSSetShaderResources(0, kSrvs, noSrv);
        c->IASetInputLayout(layout_);
        c->IASetPrimitiveTopology(topology_);
        c->IASetVertexBuffers(0, kBuffers, vb_, strides_, offsets_);
        c->IASetIndexBuffer(ib_, ibFormat_, ibOffset_);
        c->VSSetShader(vs_, vsI_, vsInstances_);
        c->PSSetShader(ps_, psI_, psInstances_);
        c->CSSetShader(cs_, csI_, csInstances_);
        c->GSSetShader(gs_, nullptr, 0);
        c->HSSetShader(hs_, nullptr, 0);
        c->DSSetShader(ds_, nullptr, 0);
        c->VSSetConstantBuffers(0, kCbs, vsCb_);
        c->PSSetConstantBuffers(0, kCbs, psCb_);
        c->CSSetConstantBuffers(0, kCbs, csCb_);
        c->VSSetSamplers(0, kSamplers, vsSamp_);
        c->PSSetSamplers(0, kSamplers, psSamp_);
        c->CSSetSamplers(0, kSamplers, csSamp_);
        c->RSSetState(raster_);
        c->RSSetViewports(viewports_, vp_);
        c->RSSetScissorRects(scissors_, sc_);
        c->OMSetBlendState(blend_, blendFactor_, sampleMask_);
        c->OMSetDepthStencilState(depthState_, stencilRef_);
        c->OMSetRenderTargets(kTargets, rtv_, dsv_);
        c->CSSetUnorderedAccessViews(0, kUavs, csUav_, nullptr);
        c->VSSetShaderResources(0, kSrvs, vsSrv_);
        c->PSSetShaderResources(0, kSrvs, psSrv_);
        c->CSSetShaderResources(0, kSrvs, csSrv_);
        if (!last)
            return;
        release(layout_), release(ib_), release(vs_), release(ps_), release(cs_), release(gs_), release(hs_), release(ds_);
        release(dsv_), release(blend_), release(depthState_), release(raster_);
        release_all(vb_), release_all(vsCb_), release_all(psCb_), release_all(csCb_), release_all(vsSrv_);
        release_all(psSrv_), release_all(csSrv_), release_all(vsSamp_), release_all(psSamp_), release_all(csSamp_);
        release_all(csUav_), release_all(rtv_);
        for (UINT i = 0; i < vsInstances_ && i < kInstances; ++i)
            release(vsI_[i]);
        for (UINT i = 0; i < psInstances_ && i < kInstances; ++i)
            release(psI_[i]);
        for (UINT i = 0; i < csInstances_ && i < kInstances; ++i)
            release(csI_[i]);
    }
    static constexpr UINT kBuffers = 4, kCbs = 8, kSrvs = 32, kSamplers = 8, kUavs = 8, kTargets = 8, kInstances = 256;
    template <class T> static void release(T*& p) {
        if (p)
            p->Release();
        p = nullptr;
    }
    template <class T, size_t N> static void release_all(T* (&a)[N]) {
        for (T*& p : a)
            release(p);
    }
    ID3D11DeviceContext* c_;
    ID3D11InputLayout* layout_ = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer* vb_[kBuffers] = {};
    UINT strides_[kBuffers] = {}, offsets_[kBuffers] = {};
    ID3D11Buffer* ib_ = nullptr;
    DXGI_FORMAT ibFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset_ = 0;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11GeometryShader* gs_ = nullptr;
    ID3D11HullShader* hs_ = nullptr;
    ID3D11DomainShader* ds_ = nullptr;
    ID3D11ClassInstance* vsI_[kInstances] = {};
    ID3D11ClassInstance* psI_[kInstances] = {};
    ID3D11ClassInstance* csI_[kInstances] = {};
    UINT vsInstances_ = 0, psInstances_ = 0, csInstances_ = 0;
    ID3D11Buffer* vsCb_[kCbs] = {};
    ID3D11Buffer* psCb_[kCbs] = {};
    ID3D11Buffer* csCb_[kCbs] = {};
    ID3D11ShaderResourceView* vsSrv_[kSrvs] = {};
    ID3D11ShaderResourceView* psSrv_[kSrvs] = {};
    ID3D11ShaderResourceView* csSrv_[kSrvs] = {};
    ID3D11SamplerState* vsSamp_[kSamplers] = {};
    ID3D11SamplerState* psSamp_[kSamplers] = {};
    ID3D11SamplerState* csSamp_[kSamplers] = {};
    ID3D11UnorderedAccessView* csUav_[kUavs] = {};
    ID3D11RenderTargetView* rtv_[kTargets] = {};
    ID3D11DepthStencilView* dsv_ = nullptr;
    ID3D11BlendState* blend_ = nullptr;
    FLOAT blendFactor_[4] = {};
    UINT sampleMask_ = 0xffffffff;
    ID3D11DepthStencilState* depthState_ = nullptr;
    UINT stencilRef_ = 0;
    ID3D11RasterizerState* raster_ = nullptr;
    UINT viewports_ = 0, scissors_ = 0;
    D3D11_VIEWPORT vp_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D11_RECT sc_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
};

}  // namespace simqvfr
