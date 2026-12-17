// Assetto Corsa's mod, 0.9.17: the fence measure's GPU pass (mod_fence_logic.h says what it counts), header-only so
// tests/ac_fence_test.cpp runs it on WARP against the CPU reference. Built with the SDK alone.
//
// One compute dispatch a view: a group of 16x16 threads a tile, each thread one pixel of the view's rectangle: its colour
// (a multisampled texture's samples averaged, as the game's resolve does; or a single-sampled picture), tone-mapped
// c / (1 + Y(c)) for linear HDR, its luma, and with the multisampled depth whether its samples' distances lie apart
// (depth = a + b / distance, as the 0.9.16 mixed map). Per tile two float4 (mean rgb and luma; luma variance, mixed
// share, pixels) into a buffer copied to a staging buffer read back frames later without waiting. With `capture` the
// pixels' tone-mapped colour and mixed flags also go into two textures of the caller's (the capture's ring). Recorded on
// its own deferred context and executed with the game's state put back (ExecuteCommandList restores it).
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "mod_fence_logic.h"

namespace acmod {

class FenceDraw {
  public:
    FenceDraw() = default;
    FenceDraw(const FenceDraw&) = delete;
    FenceDraw& operator=(const FenceDraw&) = delete;
    ~FenceDraw() { release(); }

    bool tools(ID3D11Device* device) {
        if (msCs_) return true;
        if (failed_ || !device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
        static const char kSource[] = R"(
cbuffer K : register(b0) { int4 rect; int4 info; float4 terms; int4 excl; };
// rect: x, y, w, h in the texture; info: tiles across, down, depth bound, tone-map; terms: a, b, rel, capture on;
// excl: a rectangle of the view (x, y, w, h) left out (the marker)
Texture2DMS<float4> msColour : register(t0);
Texture2D<float4> flatColour : register(t1);
Texture2DMS<float> msDepth : register(t2);
RWStructuredBuffer<float4> outTiles : register(u0);
RWTexture2D<float4> capColour : register(u1);
RWTexture2D<float> capMixed : register(u2);
groupshared float4 g0[256];
groupshared float4 g1[256];
static const float3 kY = float3(0.2126, 0.7152, 0.0722);
float Mixed(int2 p) {
    uint w, h, n;
    msDepth.GetDimensions(w, h, n);
    float lo = 1e30, hi = 0, k = 0;
    for (uint i = 0; i < n; ++i) {
        float d = msDepth.Load(p, i), e = d - terms.x;
        if (d == 0 || abs(e) < 1e-12) continue;
        float dist = abs(terms.y / e);
        lo = min(lo, dist);
        hi = max(hi, dist);
        k += 1;
    }
    return k >= 2 && hi - lo > terms.z * lo ? 1 : 0;
}
void Tile(uint3 gid, uint3 lt, uint gi, bool ms) {
    int2 q = int2(gid.xy) * 16 + int2(lt.xy);
    float4 a = 0, b = 0;
    bool inside = q.x < rect.z && q.y < rect.w;
    bool left = q.x >= excl.x && q.y >= excl.y && q.x < excl.x + excl.z && q.y < excl.y + excl.w;
    if (inside) {
        int2 p = rect.xy + q;
        float3 c = 0;
        if (ms) {
            uint w, h, n;
            msColour.GetDimensions(w, h, n);
            for (uint i = 0; i < n; ++i) c += msColour.Load(p, i).rgb;
            c /= max(n, 1u);
        } else {
            c = flatColour.Load(int3(p, 0)).rgb;
        }
        c = max(min(c, 65504.0), 0.0);  // (NaN and infinities out)
        float3 t = info.w != 0 ? c / (1 + dot(c, kY)) : c;
        float l = dot(t, kY);
        float m = info.z != 0 ? Mixed(p) : 0;
        if (!left) {
            a = float4(t, l);
            b = float4(l * l, m, 1, 0);
        }
        if (terms.w != 0) {
            capColour[q] = float4(saturate(t), 1);
            capMixed[q] = m;
        }
    }
    g0[gi] = a;
    g1[gi] = b;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) {
            g0[gi] += g0[gi + s];
            g1[gi] += g1[gi + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) {
        uint k = gid.y * (uint)info.x + gid.x;
        float n = g1[0].z;
        float4 m = n > 0 ? g0[0] / n : 0;
        float v = n > 0 ? max(g1[0].x / n - m.w * m.w, 0) : 0;
        outTiles[2 * k] = m;
        outTiles[2 * k + 1] = float4(v, n > 0 ? g1[0].y / n : 0, n, 0);
    }
}
[numthreads(16, 16, 1)]
void TilesMs(uint3 gid : SV_GroupID, uint3 lt : SV_GroupThreadID, uint gi : SV_GroupIndex) { Tile(gid, lt, gi, true); }
[numthreads(16, 16, 1)]
void TilesFlat(uint3 gid : SV_GroupID, uint3 lt : SV_GroupThreadID, uint gi : SV_GroupIndex) { Tile(gid, lt, gi, false); }
)";
        ID3DBlob* ms = nullptr;
        ID3DBlob* flat = nullptr;
        ID3DBlob* errors = nullptr;
        bool ok = SUCCEEDED(D3DCompile(kSource, sizeof(kSource) - 1, "ac_fence", nullptr, nullptr, "TilesMs", "cs_5_0",
                                       0, 0, &ms, &errors));
        drop(errors);
        ok = ok && SUCCEEDED(D3DCompile(kSource, sizeof(kSource) - 1, "ac_fence", nullptr, nullptr, "TilesFlat",
                                        "cs_5_0", 0, 0, &flat, &errors));
        drop(errors);
        const D3D11_BUFFER_DESC cb = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok &&
             SUCCEEDED(device->CreateComputeShader(ms->GetBufferPointer(), ms->GetBufferSize(), nullptr, &msCs_)) &&
             SUCCEEDED(
                 device->CreateComputeShader(flat->GetBufferPointer(), flat->GetBufferSize(), nullptr, &flatCs_)) &&
             SUCCEEDED(device->CreateBuffer(&cb, nullptr, &cb_)) && SUCCEEDED(device->CreateDeferredContext(0, &dc_));
        drop(ms);
        drop(flat);
        if (!ok) {
            release();
            failed_ = true;
            return false;
        }
        device_ = device;
        return true;
    }
    bool failed() const { return failed_; }
    // Its deferred context (the marker's draws are recorded there too, then executed restoring the game's state).
    ID3D11DeviceContext* deferred() const { return dc_; }

    // The tiles of `rect` (x, y, w, h) of `colour` (multisampled when `ms`), with the multisampled `depth` (may be null:
    // no mixed share) read at the same pixels; `exclude` (x, y, w, h in the view's pixels; w 0: none) left out. Returns
    // a staging buffer holding tw x th x 2 float4 (give it back with recycle()), or null. `capColour` / `capMixed` (may
    // be null): the view's pixels (R8G8B8A8_UNORM / R8_UNORM, at least the rectangle's size) for the capture's ring.
    ID3D11Buffer* tiles(ID3D11DeviceContext* immediate, ID3D11ShaderResourceView* colour, bool ms,
                        ID3D11ShaderResourceView* depth, const int32_t (&rect)[4], const int32_t (&exclude)[4], float a,
                        float b, bool tone, uint32_t& tw, uint32_t& th, ID3D11UnorderedAccessView* capColour = nullptr,
                        ID3D11UnorderedAccessView* capMixed = nullptr) {
        tw = th = 0;
        if (!msCs_ || !colour || rect[2] <= 0 || rect[3] <= 0) return nullptr;
        tw = static_cast<uint32_t>((rect[2] + kFenceTile - 1) / kFenceTile);
        th = static_cast<uint32_t>((rect[3] + kFenceTile - 1) / kFenceTile);
        const uint32_t bytes = tw * th * 2 * 16;
        if (!out_ || outBytes_ < bytes) {
            drop(outUav_);
            drop(out_);
            D3D11_BUFFER_DESC bd = {
                bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16};
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &out_)) ||
                FAILED(device_->CreateUnorderedAccessView(out_, nullptr, &outUav_))) {
                drop(outUav_);
                drop(out_);
                return nullptr;
            }
            outBytes_ = bytes;
        }
        ID3D11Buffer* staging = take(bytes);
        if (!staging) return nullptr;
        const bool cap = capColour && capMixed;
        const int32_t ki[12] = {rect[0],
                                rect[1],
                                rect[2],
                                rect[3],
                                static_cast<int32_t>(tw),
                                static_cast<int32_t>(th),
                                depth ? 1 : 0,
                                tone ? 1 : 0,
                                0,
                                0,
                                0,
                                0};
        uint8_t k[64] = {};
        std::memcpy(k, ki, 32);
        const float terms[4] = {a, b, kFenceMixedRel, cap ? 1.0f : 0.0f};
        std::memcpy(k + 32, terms, 16);
        std::memcpy(k + 48, exclude, 16);
        dc_->UpdateSubresource(cb_, 0, nullptr, k, 0, 0);
        dc_->CSSetShader(ms ? msCs_ : flatCs_, nullptr, 0);
        dc_->CSSetConstantBuffers(0, 1, &cb_);
        ID3D11ShaderResourceView* in[3] = {ms ? colour : nullptr, ms ? nullptr : colour, depth};
        dc_->CSSetShaderResources(0, 3, in);
        ID3D11UnorderedAccessView* uavs[3] = {outUav_, cap ? capColour : nullptr, cap ? capMixed : nullptr};
        dc_->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
        dc_->Dispatch(tw, th, 1);
        ID3D11ShaderResourceView* none[3] = {};
        ID3D11UnorderedAccessView* noUav[3] = {};
        dc_->CSSetShaderResources(0, 3, none);
        dc_->CSSetUnorderedAccessViews(0, 3, noUav, nullptr);
        const D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
        dc_->CopySubresourceRegion(staging, 0, 0, 0, 0, out_, 0, &box);
        ID3D11CommandList* list = nullptr;
        if (FAILED(dc_->FinishCommandList(FALSE, &list)) || !list) {
            recycle(staging);
            return nullptr;
        }
        immediate->ExecuteCommandList(list, TRUE);  // the game's state as it was
        list->Release();
        return staging;
    }
    // A staging buffer back (never waited for but with `wait`): true with `t` filled (tw x th tiles), false still drawing.
    static bool read(ID3D11DeviceContext* c, ID3D11Buffer* staging, uint32_t tw, uint32_t th, std::vector<FenceTile>& t,
                     bool wait = false) {
        if (!staging) return false;
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = c->Map(staging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
        t.assign(static_cast<size_t>(tw) * th, FenceTile());
        if (SUCCEEDED(hr) && m.pData) {
            const auto* f = static_cast<const float*>(m.pData);
            for (size_t k = 0; k < t.size(); ++k) {
                const float* a = f + k * 8;
                t[k].c[0] = a[0], t[k].c[1] = a[1], t[k].c[2] = a[2];
                t[k].var = a[4], t[k].mixed = a[5], t[k].n = a[6];
            }
            c->Unmap(staging, 0);
        }
        return true;
    }
    void recycle(ID3D11Buffer* staging) {
        if (!staging) return;
        if (free_.size() < 12)
            free_.push_back(staging);
        else
            staging->Release();
    }
    void release() {
        drop(msCs_);
        drop(flatCs_);
        drop(cb_);
        drop(dc_);
        drop(outUav_);
        drop(out_);
        outBytes_ = 0;
        for (ID3D11Buffer*& b : free_) drop(b);
        free_.clear();
        device_ = nullptr;
        failed_ = false;
    }

  private:
    template <class T>
    static void drop(T*& p) {
        if (p) p->Release();
        p = nullptr;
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
        D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        ID3D11Buffer* b = nullptr;
        return SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &b)) ? b : nullptr;
    }

    ID3D11Device* device_ = nullptr;  // (not held: the session's)
    ID3D11ComputeShader *msCs_ = nullptr, *flatCs_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11DeviceContext* dc_ = nullptr;
    ID3D11Buffer* out_ = nullptr;
    ID3D11UnorderedAccessView* outUav_ = nullptr;
    uint32_t outBytes_ = 0;
    std::vector<ID3D11Buffer*> free_;
    bool failed_ = false;
};

}  // namespace acmod
