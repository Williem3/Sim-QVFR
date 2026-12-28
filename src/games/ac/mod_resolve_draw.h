// Assetto Corsa's mod, 0.9.18: the resolve watch's GPU parts (mod_resolve_logic.h says what they are for), header-only so
// tests/ac_resolve_test.cpp runs them on WARP. Built with the SDK alone. Each records on its own deferred context and is
// executed with the game's state put back (ExecuteCommandList restores it).
//  - luma: an 8-bit final's stored values to their luma (Rec. 709 weights) into an R8 texture of the caller's;
//  - diff: three lumas (the frame before, the frame, the frame after): a histogram of |frame - mean(before, after)| and
//    the count brighter by over kResolveBright, into a staging buffer read back frames later without waiting;
//  - tiles: per kResolveTile tile the sum of |a - b| of two lumas (where the capture's crop goes);
//  - the game's resolve draw recorded (its pixel shader, its constant buffers copied, its samplers and shader resources)
//    and replayed over the eye's part into another target: phase j's resolve in the game's ResolveSubresource's place,
//    and 0.9.19's fix (ac_resolve_fix: replay_tools() makes only what the replay needs).
#pragma once

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "mod_resolve_logic.h"

namespace acmod {

template <class T>
inline void resolve_drop(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// The game's 14 pixel constant buffers copied with the part of each it binds. A newer Custom Shaders Patch (0.3.2) binds
// some as a range of a larger buffer (ID3D11DeviceContext1): the whole buffer is copied once for every slot of it, and
// the range bound again at the replay, so the shader reads the game's values.
struct CbRanges {
    uint32_t mask = 0;  // the slots bound with a range
    UINT first[14] = {}, num[14] = {};
};

// `own`: the copies (kept for the next record, made anew when a size changes); `use`: by slot, the copy to bind (null:
// nothing bound there). False: a copy couldn't be made (or its range not read), not replayable.
inline bool cb_snapshot(ID3D11Device* device, ID3D11DeviceContext* c, ID3D11Buffer* (&own)[14], uint32_t (&ownBytes)[14],
                        ID3D11Buffer* (&use)[14], CbRanges& ranges) {
    ranges = CbRanges();
    ID3D11Buffer* cbs[14] = {};
    ID3D11DeviceContext1* c1 = nullptr;
    if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1) {
        c1->PSGetConstantBuffers1(0, 14, cbs, ranges.first, ranges.num);
        c1->Release();
    } else {
        c->PSGetConstantBuffers(0, 14, cbs);
    }
    bool ok = true;
    for (int k = 0; k < 14; ++k) {
        use[k] = nullptr;
        if (!cbs[k]) continue;
        D3D11_BUFFER_DESC d = {};
        cbs[k]->GetDesc(&d);
        if (ranges.first[k] != 0 || (ranges.num[k] && ranges.num[k] * 16 < d.ByteWidth)) {
            ranges.mask |= 1u << k;
            ok = ok && ranges.num[k] != 0;
        }
        for (int j = 0; j < k && !use[k]; ++j)
            if (cbs[j] == cbs[k]) use[k] = use[j];  // (another slot's part of the same buffer: copied already)
        if (use[k]) continue;
        if (!own[k] || ownBytes[k] != d.ByteWidth) {
            resolve_drop(own[k]);
            const D3D11_BUFFER_DESC kd = {d.ByteWidth, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            if (FAILED(device->CreateBuffer(&kd, nullptr, &own[k]))) own[k] = nullptr;
            ownBytes[k] = own[k] ? d.ByteWidth : 0;
        }
        if (own[k]) {
            c->CopyResource(own[k], cbs[k]);
            use[k] = own[k];
        } else {
            ok = false;
        }
    }
    for (ID3D11Buffer*& b : cbs) resolve_drop(b);
    return ok;
}

// The copies bound for a replay, each with its range. The ranged slots are emptied first: a deferred context on a driver
// without command lists keeps the old range when only the range of a bound buffer changes (Microsoft's own note on
// PSSetConstantBuffers1). False: a range can't be bound here.
inline bool cb_bind(ID3D11DeviceContext* c, ID3D11Buffer* const (&use)[14], const CbRanges& ranges, uint32_t mask) {
    ID3D11Buffer* whole[14] = {};
    for (int k = 0; k < 14; ++k) whole[k] = (mask >> k & 1u) ? nullptr : use[k];
    c->PSSetConstantBuffers(0, 14, whole);
    if (!mask) return true;
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) || !c1) return false;
    for (UINT k = 0; k < 14; ++k)
        if ((mask >> k & 1u) && use[k]) c1->PSSetConstantBuffers1(k, 1, &use[k], &ranges.first[k], &ranges.num[k]);
    c1->Release();
    return true;
}

// After a replay with ranges: no slot keeps one for the context's next draw.
inline void cb_unbind(ID3D11DeviceContext* c, uint32_t mask) {
    ID3D11Buffer* none[14] = {};
    if (mask) c->PSSetConstantBuffers(0, 14, none);
}

// The game's resolve draw as last seen for an eye: what its replay binds.
struct ResolveGameState {
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb[14] = {};  // snapshots of the game's constant buffers (owned, kept for the next record)
    uint32_t cbBytes[14] = {};
    bool cbBound[14] = {};
    ID3D11Buffer* cbUse[14] = {};  // by slot, the snapshot to bind (cb's; not references) and its range
    CbRanges cbRanges;
    ID3D11SamplerState* samplers[16] = {};
    ID3D11ShaderResourceView* srvs[16] = {};
    int inputSlot = -1;  // where the scene colour sits
    DXGI_FORMAT rtvFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;  // the game's viewport
    // 0.9.19: the scene colour it read (compared only), its view's format, the scene's own format and samples.
    const void* inputRes = nullptr;
    DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN, sceneFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t samples = 0;
    int eye = -1;
    uint64_t frame = UINT64_MAX;
    bool valid = false;
    std::string why;  // not valid: why
    void drop_refs() {
        resolve_drop(ps);
        for (ID3D11SamplerState*& s : samplers) resolve_drop(s);
        for (ID3D11ShaderResourceView*& v : srvs) resolve_drop(v);
        valid = false;
    }
    void release() {
        drop_refs();
        for (ID3D11Buffer*& b : cb) resolve_drop(b);
        std::memset(cbUse, 0, sizeof(cbUse));
        cbRanges = CbRanges();
        std::memset(cbBytes, 0, sizeof(cbBytes));
    }
};

// The draw just made (its state still bound): recorded into `s` when its pixel shader reads `scene` (true).
inline bool resolve_record(ID3D11Device* device, ID3D11DeviceContext* c, const void* scene, uint64_t frame,
                           ResolveGameState& s) {
    s.drop_refs();
    s.frame = frame;
    s.inputSlot = -1;
    c->PSGetShader(&s.ps, nullptr, nullptr);
    if (!s.ps) {
        s.why = "no pixel shader bound";
        return false;
    }
    const bool copied = cb_snapshot(device, c, s.cb, s.cbBytes, s.cbUse, s.cbRanges);
    for (int k = 0; k < 14; ++k) s.cbBound[k] = s.cbUse[k] != nullptr;
    c->PSGetSamplers(0, 16, s.samplers);
    c->PSGetShaderResources(0, 16, s.srvs);
    s.inputRes = nullptr;
    s.inputFormat = DXGI_FORMAT_UNKNOWN;
    for (int k = 0; k < 16 && s.inputSlot < 0; ++k)
        if (s.srvs[k]) {
            ID3D11Resource* r = nullptr;
            s.srvs[k]->GetResource(&r);
            if (r && r == scene) {
                s.inputSlot = k;
                s.inputRes = r;
                D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
                s.srvs[k]->GetDesc(&sd);
                s.inputFormat = sd.Format;
            }
            resolve_drop(r);
        }
    s.samples = 0;
    s.sceneFormat = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* st = nullptr;
    if (scene &&
        SUCCEEDED(static_cast<ID3D11Resource*>(const_cast<void*>(scene))
                      ->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&st))) &&
        st) {
        D3D11_TEXTURE2D_DESC sd = {};
        st->GetDesc(&sd);
        s.samples = sd.SampleDesc.Count;
        s.sceneFormat = sd.Format;
        st->Release();
    }
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    s.rtvFormat = DXGI_FORMAT_UNKNOWN;
    if (rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rtv->GetDesc(&rd);
        s.rtvFormat = rd.Format;
        rtv->Release();
    }
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&nv, vp);
    s.w = nv ? static_cast<uint32_t>(vp[0].Width) : 0;
    s.h = nv ? static_cast<uint32_t>(vp[0].Height) : 0;
    s.why = !copied           ? "a constant buffer couldn't be copied"
            : s.inputSlot < 0 ? "the scene colour isn't among its shader resources"
                              : "";
    s.valid = s.why.empty();
    return s.valid;
}

class ResolveDraw {
  public:
    ResolveDraw() = default;
    ResolveDraw(const ResolveDraw&) = delete;
    ResolveDraw& operator=(const ResolveDraw&) = delete;
    ~ResolveDraw() { release(); }

    // 0.9.19: the replay's own parts alone (its vertex shader, rasterizer state, deferred context): the fix needs no more.
    bool replay_tools(ID3D11Device* device) {
        if (vs_ && raster_ && dc_) return true;
        if (replayFailed_ || !device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
        ID3DBlob *vs = nullptr, *errors = nullptr;
        bool ok = SUCCEEDED(D3DCompile(kSource, sizeof(kSource) - 1, "ac_resolve", nullptr, nullptr, "VsPosUv",
                                       "vs_5_0", 0, 0, &vs, &errors)) &&
                  vs;
        resolve_drop(errors);
        D3D11_RASTERIZER_DESC rs = {};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        ok = ok && SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) &&
             SUCCEEDED(device->CreateRasterizerState(&rs, &raster_)) &&
             SUCCEEDED(device->CreateDeferredContext(0, &dc_));
        resolve_drop(vs);
        if (!ok) {
            resolve_drop(vs_);
            resolve_drop(raster_);
            resolve_drop(dc_);
            replayFailed_ = true;
            return false;
        }
        device_ = device;
        return true;
    }
    bool tools(ID3D11Device* device) {
        if (diffCs_) return true;
        if (failed_ || !device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
        if (!replay_tools(device)) {
            failed_ = true;
            return false;
        }
        ID3DBlob *luma = nullptr, *diff = nullptr, *tiles = nullptr;
        const auto compile = [&](const char* entry, const char* profile, ID3DBlob** out) {
            ID3DBlob* errors = nullptr;
            const bool ok = SUCCEEDED(D3DCompile(kSource, sizeof(kSource) - 1, "ac_resolve", nullptr, nullptr, entry,
                                                 profile, 0, 0, out, &errors));
            resolve_drop(errors);
            return ok && *out;
        };
        const D3D11_BUFFER_DESC cb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const bool ok =
            compile("Luma", "ps_5_0", &luma) && compile("Diff", "cs_5_0", &diff) &&
            compile("Tiles", "cs_5_0", &tiles) &&
            SUCCEEDED(device->CreatePixelShader(luma->GetBufferPointer(), luma->GetBufferSize(), nullptr, &lumaPs_)) &&
            SUCCEEDED(
                device->CreateComputeShader(diff->GetBufferPointer(), diff->GetBufferSize(), nullptr, &diffCs_)) &&
            SUCCEEDED(
                device->CreateComputeShader(tiles->GetBufferPointer(), tiles->GetBufferSize(), nullptr, &tilesCs_)) &&
            SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cb_));
        for (ID3DBlob* b : {luma, diff, tiles}) resolve_drop(b);
        if (!ok) {
            resolve_drop(lumaPs_);
            resolve_drop(diffCs_);
            resolve_drop(tilesCs_);
            resolve_drop(cb_);
            failed_ = true;
            return false;
        }
        return true;
    }
    bool failed() const { return failed_; }

  private:
    static constexpr char kSource[] = R"(
#define BINS 1024
#define BRIGHT 0.1
static const float3 kY = float3(0.2126, 0.7152, 0.0722);
struct PosUv { float4 pos : SV_Position; float4 uv : TEXCOORD0; };
PosUv VsPosUv(uint id : SV_VertexID) {
    PosUv o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = float4(uv, 0, 0);
    return o;
}
Texture2D<float4> pic : register(t0);
float Luma(float4 p : SV_Position) : SV_Target { return dot(saturate(pic.Load(int3(p.xy, 0)).rgb), kY); }
cbuffer K : register(b0) { uint4 size; };
Texture2D<float> La : register(t0);
Texture2D<float> Lb : register(t1);
Texture2D<float> Lc : register(t2);
RWByteAddressBuffer hist : register(u0);
groupshared uint gh[BINS + 1];
[numthreads(16, 16, 1)]
void Diff(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    for (uint i = gi; i < BINS + 1; i += 256) gh[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < size.x && id.y < size.y) {
        float d = Lb[id.xy] - 0.5 * (La[id.xy] + Lc[id.xy]);
        uint was;
        InterlockedAdd(gh[min(BINS - 1, (uint)(abs(d) * BINS))], 1, was);
        if (d > BRIGHT) InterlockedAdd(gh[BINS], 1, was);
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = gi; j < BINS + 1; j += 256)
        if (gh[j]) hist.InterlockedAdd(j * 4, gh[j]);
}
groupshared uint gt[256];
[numthreads(16, 16, 1)]
void Tiles(uint3 gid : SV_GroupID, uint3 lt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    uint s = 0;
    for (uint y = 0; y < 4; ++y)
        for (uint x = 0; x < 4; ++x) {
            uint2 p = gid.xy * 64 + lt.xy * 4 + uint2(x, y);
            if (p.x < size.x && p.y < size.y) s += (uint)(abs(La[p] - Lb[p]) * 255.0 + 0.5);
        }
    gt[gi] = s;
    GroupMemoryBarrierWithGroupSync();
    for (uint k = 128; k > 0; k >>= 1) {
        if (gi < k) gt[gi] += gt[gi + k];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) hist.Store((gid.y * size.z + gid.x) * 4, gt[0]);
}
)";

  public:
    // `src` (an 8-bit picture's view, its stored values) to its luma in `out` (an R8 target), w x h from 0,0.
    bool luma(ID3D11DeviceContext* immediate, ID3D11ShaderResourceView* src, ID3D11RenderTargetView* out, uint32_t w,
              uint32_t h) {
        if (!lumaPs_ || !src || !out || !w || !h) return false;
        begin_draw(w, h);
        dc_->PSSetShader(lumaPs_, nullptr, 0);
        dc_->PSSetShaderResources(0, 1, &src);
        dc_->OMSetRenderTargets(1, &out, nullptr);
        dc_->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        dc_->PSSetShaderResources(0, 1, &none);
        dc_->OMSetRenderTargets(0, nullptr, nullptr);
        return execute(immediate);
    }
    // The middle frame `b` against the mean of `a` and `c` (R8 lumas, w x h): a staging buffer of kResolveBins + 1
    // uints (give it back with recycle()), or null.
    ID3D11Buffer* diff(ID3D11DeviceContext* immediate, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b,
                       ID3D11ShaderResourceView* c, uint32_t w, uint32_t h) {
        const uint32_t bytes = (kResolveBins + 1) * 4;
        if (!diffCs_ || !a || !b || !c || !w || !h || !out(bytes)) return nullptr;
        ID3D11Buffer* staging = take(bytes);
        if (!staging) return nullptr;
        const UINT zero[4] = {};
        dc_->ClearUnorderedAccessViewUint(outUav_, zero);
        const uint32_t k[4] = {w, h, 0, 0};
        dc_->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
        dc_->CSSetShader(diffCs_, nullptr, 0);
        dc_->CSSetConstantBuffers(0, 1, &cb_);
        ID3D11ShaderResourceView* in[3] = {a, b, c};
        dc_->CSSetShaderResources(0, 3, in);
        dc_->CSSetUnorderedAccessViews(0, 1, &outUav_, nullptr);
        dc_->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
        return finish_compute(immediate, staging, bytes);
    }
    // Per tile of kResolveTile px the sum of |a - b| in 8-bit steps: a staging buffer of tw x th uints, or null.
    ID3D11Buffer* tiles(ID3D11DeviceContext* immediate, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b,
                        uint32_t w, uint32_t h, uint32_t& tw, uint32_t& th) {
        tw = (w + kResolveTile - 1) / kResolveTile;
        th = (h + kResolveTile - 1) / kResolveTile;
        const uint32_t bytes = tw * th * 4;
        if (!tilesCs_ || !a || !b || !w || !h || !out(bytes)) return nullptr;
        ID3D11Buffer* staging = take(bytes);
        if (!staging) return nullptr;
        const uint32_t k[4] = {w, h, tw, 0};
        dc_->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
        dc_->CSSetShader(tilesCs_, nullptr, 0);
        dc_->CSSetConstantBuffers(0, 1, &cb_);
        ID3D11ShaderResourceView* in[2] = {a, b};
        dc_->CSSetShaderResources(0, 2, in);
        dc_->CSSetUnorderedAccessViews(0, 1, &outUav_, nullptr);
        dc_->Dispatch(tw, th, 1);
        return finish_compute(immediate, staging, bytes);
    }
    // A staging buffer's `n` uints back (never waited for but with `wait`): true with `out` filled, false still drawing.
    static bool read(ID3D11DeviceContext* c, ID3D11Buffer* staging, uint32_t n, std::vector<uint32_t>& out,
                     bool wait = false) {
        if (!staging) return false;
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
        out.assign(n, 0);
        if (SUCCEEDED(hr) && m.pData) {
            std::memcpy(out.data(), m.pData, static_cast<size_t>(n) * 4);
            c->Unmap(staging, 0);
        }
        return true;
    }
    void recycle(ID3D11Buffer* staging) {
        if (!staging) return;
        if (free_.size() < 16)
            free_.push_back(staging);
        else
            staging->Release();
    }

    // The game's resolve draw replayed: its pixel shader with its recorded state over 0,0 w x h into `rtv`, the scene
    // colour at its input slot (`input`: this call's scene colour where the recording's view is of another texture).
    bool replay(ID3D11DeviceContext* immediate, const ResolveGameState& s, ID3D11RenderTargetView* rtv, uint32_t w,
                uint32_t h, ID3D11ShaderResourceView* input = nullptr) {
        if (!vs_ || !s.valid || !s.ps || !rtv || !w || !h || s.inputSlot < 0 || s.inputSlot > 15) return false;
        begin_draw(w, h);
        dc_->PSSetShader(s.ps, nullptr, 0);
        const bool bound = cb_bind(dc_, s.cbUse, s.cbRanges, s.cbRanges.mask);
        dc_->PSSetSamplers(0, 16, s.samplers);
        ID3D11ShaderResourceView* srvs[16];
        std::memcpy(srvs, s.srvs, sizeof(srvs));
        if (input) srvs[s.inputSlot] = input;
        dc_->PSSetShaderResources(0, 16, srvs);
        dc_->OMSetRenderTargets(1, &rtv, nullptr);
        if (bound) dc_->Draw(3, 0);
        cb_unbind(dc_, s.cbRanges.mask);
        ID3D11ShaderResourceView* none[16] = {};
        dc_->PSSetShaderResources(0, 16, none);
        dc_->OMSetRenderTargets(0, nullptr, nullptr);
        return execute(immediate) && bound;
    }

    void release() {
        resolve_drop(vs_);
        resolve_drop(lumaPs_);
        resolve_drop(diffCs_);
        resolve_drop(tilesCs_);
        resolve_drop(raster_);
        resolve_drop(cb_);
        resolve_drop(dc_);
        resolve_drop(outUav_);
        resolve_drop(out_);
        outBytes_ = 0;
        for (ID3D11Buffer*& b : free_) resolve_drop(b);
        free_.clear();
        device_ = nullptr;
        failed_ = replayFailed_ = false;
    }

  private:
    void begin_draw(uint32_t w, uint32_t h) {
        dc_->IASetInputLayout(nullptr);
        dc_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc_->VSSetShader(vs_, nullptr, 0);
        dc_->RSSetState(raster_);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        dc_->RSSetViewports(1, &vp);
        dc_->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        dc_->OMSetDepthStencilState(nullptr, 0);
    }
    bool execute(ID3D11DeviceContext* immediate) {
        ID3D11CommandList* list = nullptr;
        if (FAILED(dc_->FinishCommandList(FALSE, &list)) || !list) return false;
        immediate->ExecuteCommandList(list, TRUE);  // the game's state as it was
        list->Release();
        return true;
    }
    bool out(uint32_t bytes) {
        if (out_ && outBytes_ >= bytes) return true;
        resolve_drop(outUav_);
        resolve_drop(out_);
        outBytes_ = 0;
        const D3D11_BUFFER_DESC bd = {
            bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = bytes / 4;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &out_)) ||
            FAILED(device_->CreateUnorderedAccessView(out_, &ud, &outUav_))) {
            resolve_drop(outUav_);
            resolve_drop(out_);
            return false;
        }
        outBytes_ = bytes;
        return true;
    }
    ID3D11Buffer* finish_compute(ID3D11DeviceContext* immediate, ID3D11Buffer* staging, uint32_t bytes) {
        ID3D11ShaderResourceView* none[3] = {};
        ID3D11UnorderedAccessView* noUav = nullptr;
        dc_->CSSetShaderResources(0, 3, none);
        dc_->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        const D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
        dc_->CopySubresourceRegion(staging, 0, 0, 0, 0, out_, 0, &box);
        if (!execute(immediate)) {
            recycle(staging);
            return nullptr;
        }
        return staging;
    }
    ID3D11Buffer* take(uint32_t bytes) {
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            D3D11_BUFFER_DESC d = {};
            (*it)->GetDesc(&d);
            if (d.ByteWidth >= bytes) {
                ID3D11Buffer* b = *it;
                free_.erase(it);
                return b;
            }
        }
        const D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ID3D11Buffer* b = nullptr;
        return SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &b)) ? b : nullptr;
    }

    ID3D11Device* device_ = nullptr;  // (not held: the session's)
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* lumaPs_ = nullptr;
    ID3D11ComputeShader *diffCs_ = nullptr, *tilesCs_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11DeviceContext* dc_ = nullptr;
    ID3D11Buffer* out_ = nullptr;
    ID3D11UnorderedAccessView* outUav_ = nullptr;
    uint32_t outBytes_ = 0;
    std::vector<ID3D11Buffer*> free_;
    bool failed_ = false, replayFailed_ = false;
};

// 0.9.19, the fix's GPU side (W0 drives it, tests/ac_resolve_test.cpp alike): the game's resolve draw as last recorded
// (from either eye: one shader and one constant buffer for both, the newest values the best this frame can have) and its
// replay in place of the game's ResolveSubresource of an eye's scene when the recording fits the call.
class ResolveFix {
  public:
    ResolveFix() = default;
    ResolveFix(const ResolveFix&) = delete;
    ResolveFix& operator=(const ResolveFix&) = delete;
    ~ResolveFix() { release(); }

    // Right after the game's resolve draw (its state still bound). `refuse`: a reason of the caller's not to replay it.
    bool record(ID3D11Device* device, ID3D11DeviceContext* c, const void* scene, uint64_t frame, int eye,
                const char* refuse = nullptr) {
        seen_ = true;
        resolve_record(device, c, scene, frame, s_);
        s_.eye = eye;
        if (s_.valid && refuse) {
            s_.valid = false;
            s_.why = refuse;
        }
        return s_.valid;
    }
    bool seen() const { return seen_; }
    const ResolveGameState& state() const { return s_; }
    ResolveFixRecord rec() const {
        ResolveFixRecord r;
        r.seen = seen_;
        r.valid = s_.valid;
        r.frame = s_.frame;
        r.eye = s_.eye;
        r.samples = s_.samples;
        r.sceneFormat = static_cast<uint32_t>(s_.sceneFormat);
        r.targetFormat = static_cast<uint32_t>(s_.rtvFormat);
        r.w = s_.w;
        r.h = s_.h;
        return r;
    }
    // The call this frame as the plan sees it.
    static ResolveFixCall call_of(void* dst, void* src, uint32_t format, uint32_t w, uint32_t h, uint64_t frame) {
        ResolveFixCall c;
        c.frame = frame;
        c.format = format;
        c.w = w;
        c.h = h;
        D3D11_TEXTURE2D_DESC sd = {}, dd = {};
        if (desc(src, sd)) {
            c.samples = sd.SampleDesc.Count;
            c.sceneFormat = static_cast<uint32_t>(sd.Format);
        }
        c.target = desc(dst, dd) && (dd.BindFlags & D3D11_BIND_RENDER_TARGET) && dd.SampleDesc.Count == 1;
        return c;
    }
    // The game's ResolveSubresource of the scene `src` into `dst` (the eye's part w x h, `format` the call's): done the
    // game's way (Done) or why not (the caller then lets its plain average go on).
    ResolveFixWhy resolve(ID3D11Device* device, ID3D11DeviceContext* c, ResolveDraw& draw, void* dst, void* src,
                          uint32_t format, uint32_t w, uint32_t h, uint64_t frame, bool on) {
        const ResolveFixWhy why = resolve_fix_plan(on, rec(), call_of(dst, src, format, w, h, frame));
        if (why != ResolveFixWhy::Done) return why;
        if (!draw.replay_tools(device)) return ResolveFixWhy::Tools;
        if (dstOf_ != dst || dstFormat_ != format || !dstRtv_) {
            resolve_drop(dstRtv_);
            dstOf_ = dst;
            dstFormat_ = format;
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = static_cast<DXGI_FORMAT>(format);
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (FAILED(device->CreateRenderTargetView(static_cast<ID3D11Resource*>(dst), &rd, &dstRtv_)))
                dstRtv_ = nullptr;
        }
        if (!dstRtv_) return ResolveFixWhy::View;
        if (!draw.replay(c, s_, dstRtv_, w, h, input(device, src))) return ResolveFixWhy::Failed;
        return ResolveFixWhy::Done;
    }
    // The scene colour `scene` at the recording's input slot: null where the recorded view is of it (else a view of the
    // mod's in the recorded view's format; null too where it can't be made).
    ID3D11ShaderResourceView* input(ID3D11Device* device, void* scene) {
        if (!scene || scene == s_.inputRes) return nullptr;
        if (inputOf_ != scene || inputFormat_ != s_.inputFormat || !input_) {
            resolve_drop(input_);
            inputOf_ = scene;
            inputFormat_ = s_.inputFormat;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = s_.inputFormat;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            if (FAILED(device->CreateShaderResourceView(static_cast<ID3D11Resource*>(scene), &sd, &input_)))
                input_ = nullptr;
        }
        return input_;
    }
    void release() {
        s_.release();
        s_ = ResolveGameState();
        resolve_drop(dstRtv_);
        resolve_drop(input_);
        dstOf_ = inputOf_ = nullptr;
        dstFormat_ = 0;
        inputFormat_ = DXGI_FORMAT_UNKNOWN;
        seen_ = false;
    }

  private:
    static bool desc(void* resource, D3D11_TEXTURE2D_DESC& d) {
        auto* r = static_cast<ID3D11Resource*>(resource);
        ID3D11Texture2D* t = nullptr;
        if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
            return false;
        t->GetDesc(&d);
        t->Release();
        return true;
    }
    ResolveGameState s_;
    bool seen_ = false;
    ID3D11RenderTargetView* dstRtv_ = nullptr;
    void* dstOf_ = nullptr;  // (compared only)
    uint32_t dstFormat_ = 0;
    ID3D11ShaderResourceView* input_ = nullptr;
    void* inputOf_ = nullptr;  // (compared only)
    DXGI_FORMAT inputFormat_ = DXGI_FORMAT_UNKNOWN;
};

}  // namespace acmod
