// The two warps of tests/framegen_paced_d3d12_warp_test.cpp side by side: the scenes' inputs without an engine, the
// devices' helpers, the D3D11 run of the shared shader's push and land passes (the reference maps), one draw on both
// with its comparison, and the gate and control lines. Included by that test alone.
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "layer/framegen_paced/warp.h"
#include "layer/framegen_paced/warp_shader.h"
#include "layer/framegen_paced_d3d12/warp.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace w11 = simqvfr::layer::framegen_paced::warp;
namespace w12 = simqvfr::layer::framegen_paced_d3d12::warp12;
using w11::Pose;
using w11::Vec2;

constexpr float kPictureLimit = 1.0f / 255;  // in the target's own units
constexpr float kPushLimitPx = 1.0f / 1024;
constexpr const char* kName = "framegen_paced_d3d12_warp";

ComPtr<ID3D11Device> d11;
ComPtr<ID3D11DeviceContext> c11;
ComPtr<ID3D12Device> d12;
ComPtr<ID3D12CommandQueue> q12;
ComPtr<ID3D12Fence> f12;
ComPtr<ID3D12CommandAllocator> a12;
ComPtr<ID3D12GraphicsCommandList> l12;
uint64_t fenceValue = 0;
HANDLE fenceEvent = nullptr;

// ---------------------------------------------------------------- engine-neutral inputs

struct TexData {
    uint32_t w = 0, h = 0, slices = 1, texelBytes = 4;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::vector<uint8_t> bytes;  // slice after slice, rows tight
};
template <class T>
TexData tex_of(uint32_t w, uint32_t h, DXGI_FORMAT f, const std::vector<T>& texels, uint32_t slices = 1) {
    TexData t{w, h, slices, (uint32_t)sizeof(T), f, {}};
    t.bytes.resize((size_t)w * h * slices * sizeof(T));
    if (!texels.empty())
        std::memcpy(t.bytes.data(), texels.data(), std::min(t.bytes.size(), texels.size() * sizeof(T)));
    return t;
}

struct ViewData {
    TexData motion, depth;
    bool hasMotion = true;
    std::vector<Vec2> v;
    uint32_t w = 0, h = 0;
    float unit[2] = {1, 1}, depthTerms[2] = {}, jitter[2] = {}, tan[4] = {}, prevTan[4] = {};
    float turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, prevTurn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool headInVectors = true;
};
struct EyeData {
    TexData colour;
    DXGI_FORMAT view = DXGI_FORMAT_R32G32B32A32_FLOAT;  // the format both read and draw through
    uint32_t x = 0, y = 0, slice = 0, w = 0, h = 0;
    float tan[4] = {};
    ViewData outer, focus;
    bool hasFocus = false;
    float feather = 0;
    Pose pose, before;
    float drift[3] = {};
    int64_t time = 0, beforeTime = 0;
    TexData target;  // its first content
};

struct Pixel {
    float r = 0, g = 0, b = 0, a = 1;
};

constexpr float kNear = 0.015f;
constexpr float kTan[4] = {-1.3448f, 1.1249f, 1.0307f, -1.0307f};  // the Dream Air's left eye
constexpr float kNoJitter[2] = {};

ViewData make_view(uint32_t w, uint32_t h, const float (&tan)[4], const float (&prevTan)[4], const float (&jitter)[2],
                   const std::function<Vec2(float, float, float)>& motion,
                   const std::function<float(float, float)>& metres) {
    ViewData d;
    d.w = w;
    d.h = h;
    std::vector<float> depth;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float px = x + 0.5f - jitter[0], py = y + 0.5f - jitter[1];
            const float z = metres(px, py);
            depth.push_back(z < 1e29f ? kNear / z : 0);
            d.v.push_back(motion(px, py, z));
        }
    d.motion = tex_of(w, h, DXGI_FORMAT_R32G32_FLOAT, d.v);
    d.depth = tex_of(w, h, DXGI_FORMAT_R32_FLOAT, depth);
    d.depthTerms[1] = kNear;
    std::memcpy(d.jitter, jitter, sizeof(d.jitter));
    std::memcpy(d.tan, tan, sizeof(d.tan));
    std::memcpy(d.prevTan, prevTan, sizeof(d.prevTan));
    return d;
}
std::vector<Pixel> places(uint32_t w, uint32_t h) {
    std::vector<Pixel> px;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) px.push_back({x + 0.5f, y + 0.5f, 0, 1});
    return px;
}
EyeData make_eye(uint32_t w, uint32_t h, const float (&tan)[4], const std::vector<Pixel>& image,
                 const ViewData& outer) {
    EyeData e;
    e.colour = tex_of(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, image);
    e.target = tex_of(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, std::vector<Pixel>{});
    e.w = w;
    e.h = h;
    std::memcpy(e.tan, tan, sizeof(e.tan));
    e.outer = outer;
    return e;
}
Pose look(float yaw, float pitch, float x, float y, float z) {
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {{cy * sp, sy * cp, -sy * sp, cy * cp}, {x, y, z}};
}
Vec2 projected(const Pose& now, const Pose& before, const float (&tan)[4], const float (&prevTan)[4], float w, float h,
               float x, float y, float metres) {
    float n[9], b[9];
    w11::pose_matrix(now, n);
    w11::pose_matrix(before, b);
    const float far_ = std::min(metres, 1e7f);
    const float d[3] = {(tan[0] + x / w * (tan[1] - tan[0])) * far_, (tan[2] - y / h * (tan[2] - tan[3])) * far_,
                        -far_};
    float world[3], v[3];
    for (int r = 0; r < 3; ++r) world[r] = n[r * 3] * d[0] + n[r * 3 + 1] * d[1] + n[r * 3 + 2] * d[2] + now.p[r];
    for (int r = 0; r < 3; ++r) {
        v[r] = 0;
        for (int c = 0; c < 3; ++c) v[r] += b[c * 3 + r] * (world[c] - before.p[c]);
    }
    return {(v[0] / -v[2] - prevTan[0]) / (prevTan[1] - prevTan[0]) * w - x,
            (prevTan[2] - v[1] / -v[2]) / (prevTan[2] - prevTan[3]) * h - y};
}

// ---------------------------------------------------------------- D3D12 helpers

int debug_errors() {
    ComPtr<ID3D12InfoQueue> q;
    if (FAILED(d12.As(&q))) return 0;
    int errors = 0;
    const UINT64 count = q->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T size = 0;
        q->GetMessage(i, nullptr, &size);
        std::vector<char> b(size);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
        if (SUCCEEDED(q->GetMessage(i, m, &size)) &&
            (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
            if (errors < 3) std::printf("     debug layer: %s\n", m->pDescription);
            ++errors;
        }
    }
    q->ClearStoredMessages();
    return errors;
}

// Records with `f`, sends, waits: the fence value it was sent with.
uint64_t run12(const std::function<void(ID3D12GraphicsCommandList*)>& f) {
    a12->Reset();
    l12->Reset(a12.Get(), nullptr);
    f(l12.Get());
    l12->Close();
    ID3D12CommandList* lists[1] = {l12.Get()};
    q12->ExecuteCommandLists(1, lists);
    q12->Signal(f12.Get(), ++fenceValue);
    if (f12->GetCompletedValue() < fenceValue) {
        f12->SetEventOnCompletion(fenceValue, fenceEvent);
        WaitForSingleObject(fenceEvent, 30000);
    }
    return fenceValue;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

ComPtr<ID3D12Resource> buffer12(D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{type};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = std::max<uint64_t>(bytes, 256);
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> b;
    d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&b));
    return b;
}

// A texture of `t` resting in `state`.
ComPtr<ID3D12Resource> tex12(const TexData& t, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = t.w;
    d.Height = t.h;
    d.DepthOrArraySize = (UINT16)t.slices;
    d.MipLevels = 1;
    d.Format = t.format;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&r))))
        return nullptr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(t.slices);
    std::vector<UINT> rows(t.slices);
    std::vector<UINT64> rowBytes(t.slices);
    UINT64 total = 0;
    d12->GetCopyableFootprints(&d, 0, t.slices, 0, fp.data(), rows.data(), rowBytes.data(), &total);
    ComPtr<ID3D12Resource> up = buffer12(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* p = nullptr;
    up->Map(0, nullptr, reinterpret_cast<void**>(&p));
    const size_t sliceBytes = (size_t)t.w * t.h * t.texelBytes;
    for (UINT s = 0; s < t.slices; ++s)
        for (UINT y = 0; y < t.h; ++y)
            std::memcpy(p + fp[s].Offset + (size_t)y * fp[s].Footprint.RowPitch,
                        t.bytes.data() + s * sliceBytes + (size_t)y * t.w * t.texelBytes, (size_t)t.w * t.texelBytes);
    up->Unmap(0, nullptr);
    run12([&](ID3D12GraphicsCommandList* l) {
        for (UINT s = 0; s < t.slices; ++s) {
            D3D12_TEXTURE_COPY_LOCATION dst{r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.SubresourceIndex = s;
            src.PlacedFootprint = fp[s];
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        const D3D12_RESOURCE_BARRIER b = transition(r.Get(), D3D12_RESOURCE_STATE_COPY_DEST, state);
        l->ResourceBarrier(1, &b);
    });
    return r;
}

// Slice `slice` of `r` (resting in `state`), rows tight.
std::vector<uint8_t> read12(ID3D12Resource* r, D3D12_RESOURCE_STATES state, UINT slice, UINT texelBytes) {
    D3D12_RESOURCE_DESC d = r->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    d12->GetCopyableFootprints(&d, slice * d.MipLevels, 1, 0, &fp, &rows, &rowBytes, &total);
    ComPtr<ID3D12Resource> back = buffer12(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    run12([&](ID3D12GraphicsCommandList* l) {
        D3D12_RESOURCE_BARRIER b = transition(r, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) l->ResourceBarrier(1, &b);
        fp.Offset = 0;
        D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = fp;
        src.SubresourceIndex = slice * d.MipLevels;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) l->ResourceBarrier(1, &b);
    });
    std::vector<uint8_t> out((size_t)d.Width * d.Height * texelBytes);
    uint8_t* p = nullptr;
    back->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(out.data() + (size_t)y * d.Width * texelBytes, p + (size_t)y * fp.Footprint.RowPitch,
                    (size_t)d.Width * texelBytes);
    back->Unmap(0, nullptr);
    return out;
}

// ---------------------------------------------------------------- D3D11 helpers

ComPtr<ID3D11Texture2D> tex11(const TexData& t, UINT bind) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = t.w;
    d.Height = t.h;
    d.MipLevels = 1;
    d.ArraySize = t.slices;
    d.Format = t.format;
    d.SampleDesc.Count = 1;
    d.BindFlags = bind;
    std::vector<D3D11_SUBRESOURCE_DATA> init(t.slices);
    for (UINT s = 0; s < t.slices; ++s)
        init[s] = {t.bytes.data() + (size_t)s * t.w * t.h * t.texelBytes, t.w * t.texelBytes, 0};
    ComPtr<ID3D11Texture2D> r;
    d11->CreateTexture2D(&d, init.data(), &r);
    return r;
}
ComPtr<ID3D11ShaderResourceView> srv11(const TexData& t) {
    ComPtr<ID3D11ShaderResourceView> s;
    if (ComPtr<ID3D11Texture2D> r = tex11(t, D3D11_BIND_SHADER_RESOURCE))
        d11->CreateShaderResourceView(r.Get(), nullptr, &s);
    return s;
}
std::vector<uint8_t> read11(ID3D11Texture2D* t, UINT slice, UINT texelBytes) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.ArraySize = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> s;
    d11->CreateTexture2D(&d, nullptr, &s);
    c11->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, t, slice, nullptr);
    std::vector<uint8_t> out((size_t)d.Width * d.Height * texelBytes);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c11->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(out.data() + (size_t)y * d.Width * texelBytes, (const uint8_t*)m.pData + (size_t)y * m.RowPitch,
                    (size_t)d.Width * texelBytes);
    c11->Unmap(s.Get(), 0);
    return out;
}

// ---------------------------------------------------------------- the reference maps on D3D11

// push_ps, reduce_ps and land_cs of the shared shader run on D3D11 from the shared constants (w12::push_constants and
// friends): the maps the D3D12 warp's passes must make.
struct RefPipe {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> push, reduce;
    ComPtr<ID3D11ComputeShader> land;
    ComPtr<ID3D11Buffer> cb[2];
    ComPtr<ID3D11SamplerState> samplers[2];
    bool made = false;
} ref;

bool make_ref() {
    if (ref.made) return true;
    auto compile = [](const char* entry, const char* profile, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errors;
        return SUCCEEDED(D3DCompile(w11::kShader, sizeof(w11::kShader) - 1, "ref", nullptr, nullptr, entry, profile,
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors));
    };
    ComPtr<ID3DBlob> vs, push, reduce, land;
    if (!compile("full_vs", "vs_5_0", vs) || !compile("push_ps", "ps_5_0", push) ||
        !compile("reduce_ps", "ps_5_0", reduce) || !compile("land_cs", "cs_5_0", land))
        return false;
    d11->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &ref.vs);
    d11->CreatePixelShader(push->GetBufferPointer(), push->GetBufferSize(), nullptr, &ref.push);
    d11->CreatePixelShader(reduce->GetBufferPointer(), reduce->GetBufferSize(), nullptr, &ref.reduce);
    d11->CreateComputeShader(land->GetBufferPointer(), land->GetBufferSize(), nullptr, &ref.land);
    D3D11_BUFFER_DESC b{};
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    b.ByteWidth = sizeof(w12::WarpCb);
    d11->CreateBuffer(&b, nullptr, &ref.cb[0]);
    b.ByteWidth = sizeof(w12::PushCb);
    d11->CreateBuffer(&b, nullptr, &ref.cb[1]);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    d11->CreateSamplerState(&sd, &ref.samplers[0]);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    d11->CreateSamplerState(&sd, &ref.samplers[1]);
    ref.made = ref.vs && ref.push && ref.reduce && ref.land;
    return ref.made;
}

struct RefMap {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ShaderResourceView> srv;
};
RefMap ref_map(UINT w, UINT h, DXGI_FORMAT f, bool uav) {
    RefMap m;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET);
    d11->CreateTexture2D(&d, nullptr, &m.tex);
    if (uav)
        d11->CreateUnorderedAccessView(m.tex.Get(), nullptr, &m.uav);
    else
        d11->CreateRenderTargetView(m.tex.Get(), nullptr, &m.rtv);
    d11->CreateShaderResourceView(m.tex.Get(), nullptr, &m.srv);
    return m;
}
void ref_pass(std::initializer_list<ID3D11RenderTargetView*> to, UINT w, UINT h, ID3D11PixelShader* ps,
              std::initializer_list<ID3D11ShaderResourceView*> in) {
    const D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    c11->RSSetViewports(1, &vp);
    c11->OMSetRenderTargets((UINT)to.size(), to.begin(), nullptr);
    c11->PSSetShaderResources(1, (UINT)in.size(), in.begin());
    c11->PSSetShader(ps, nullptr, 0);
    c11->Draw(3, 0);
    ID3D11ShaderResourceView* none[4] = {};
    c11->PSSetShaderResources(1, (UINT)in.size(), none);
    c11->OMSetRenderTargets(0, nullptr, nullptr);
}

// The engine's view of the inputs: the same for the constants of both sides.
w12::ViewSource view12_of(const ViewData& v) {
    w12::ViewSource s;
    s.w = v.w;
    s.h = v.h;
    std::memcpy(s.unit, v.unit, sizeof(s.unit));
    std::memcpy(s.depthTerms, v.depthTerms, sizeof(s.depthTerms));
    std::memcpy(s.jitter, v.jitter, sizeof(s.jitter));
    std::memcpy(s.tan, v.tan, sizeof(s.tan));
    std::memcpy(s.prevTan, v.prevTan, sizeof(s.prevTan));
    std::memcpy(s.turn, v.turn, sizeof(s.turn));
    std::memcpy(s.prevTurn, v.prevTurn, sizeof(s.prevTurn));
    s.headInVectors = v.headInVectors;
    return s;
}
w12::EyeSource eye12_of(const EyeData& e) {
    w12::EyeSource s;
    s.x = e.x, s.y = e.y, s.slice = e.slice, s.w = e.w, s.h = e.h;
    std::memcpy(s.tan, e.tan, sizeof(s.tan));
    s.outer = view12_of(e.outer);
    s.focus = view12_of(e.focus);
    s.hasFocus = e.hasFocus;
    s.feather = e.feather;
    s.pose = e.pose;
    s.before = e.before;
    std::memcpy(s.drift, e.drift, sizeof(s.drift));
    s.time = e.time;
    s.beforeTime = e.beforeTime;
    return s;
}

// The push and landing maps of view `v` (0 outer, 1 focus) the D3D12 warp's draw should have made, as raw texels.
// `reduced`: the focus view read at `rw` x `rh` (the D3D12 warp's reduced maps' size).
bool ref_maps(const EyeData& e, int v, float fraction, bool reduced, UINT rw, UINT rh, std::vector<uint8_t>& push,
              std::vector<uint8_t>& land) {
    if (!make_ref()) return false;
    const w12::EyeSource s = eye12_of(e);
    const ViewData& data = v ? e.focus : e.outer;
    w12::ViewSource view = v ? s.focus : s.outer;
    ComPtr<ID3D11ShaderResourceView> motion = srv11(data.motion), depth = srv11(data.depth);
    RefMap rm, rd;
    if (v && reduced) {
        rm = ref_map(rw, rh, DXGI_FORMAT_R16G16_FLOAT, false);
        rd = ref_map(rw, rh, DXGI_FORMAT_R32_FLOAT, false);
        const w12::PushCb k = w12::reduce_constants(view, rw, rh);
        c11->UpdateSubresource(ref.cb[1].Get(), 0, nullptr, &k, 0, 0);
        ID3D11Buffer* cbs[2] = {ref.cb[0].Get(), ref.cb[1].Get()};
        c11->PSSetConstantBuffers(0, 2, cbs);
        c11->VSSetShader(ref.vs.Get(), nullptr, 0);
        c11->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ref_pass({rm.rtv.Get(), rd.rtv.Get()}, rw, rh, ref.reduce.Get(), {motion.Get(), depth.Get()});
        view.jitter[0] *= (float)rw / (float)view.w;
        view.jitter[1] *= (float)rh / (float)view.h;
        view.unit[0] = view.unit[1] = 1;
        view.w = rw, view.h = rh;
        motion = rm.srv;
        depth = rd.srv;
    }
    w12::ViewSource focus = s.focus;
    if (reduced) {
        focus.jitter[0] *= (float)rw / (float)focus.w;
        focus.jitter[1] *= (float)rh / (float)focus.h;
        focus.unit[0] = focus.unit[1] = 1;
        focus.w = rw, focus.h = rh;
    }
    const w11::Head head = w11::head_of(s.pose, s.before);
    const w12::WarpCb wk = w12::warp_constants(s, e.hasFocus ? &focus : nullptr, false, false, fraction, head, true,
                                               e.colour.w, e.colour.h);
    const w12::PushCb pk = w12::push_constants(s, view, w11::head_in_view(head, view.turn, view.prevTurn), true);
    c11->UpdateSubresource(ref.cb[0].Get(), 0, nullptr, &wk, 0, 0);
    c11->UpdateSubresource(ref.cb[1].Get(), 0, nullptr, &pk, 0, 0);
    ID3D11Buffer* cbs[2] = {ref.cb[0].Get(), ref.cb[1].Get()};
    ID3D11SamplerState* samplers[2] = {ref.samplers[0].Get(), ref.samplers[1].Get()};
    c11->PSSetConstantBuffers(0, 2, cbs);
    c11->CSSetConstantBuffers(0, 2, cbs);
    c11->PSSetSamplers(0, 2, samplers);
    c11->CSSetSamplers(0, 2, samplers);
    c11->VSSetShader(ref.vs.Get(), nullptr, 0);
    c11->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    RefMap pm = ref_map(view.w, view.h, DXGI_FORMAT_R16G16_FLOAT, false),
           lm = ref_map(view.w, view.h, DXGI_FORMAT_R32_UINT, true);
    ref_pass({pm.rtv.Get()}, view.w, view.h, ref.push.Get(), {motion.Get(), depth.Get()});
    const UINT nowhere[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
    c11->ClearUnorderedAccessViewUint(lm.uav.Get(), nowhere);
    ID3D11ShaderResourceView* in[2] = {pm.srv.Get(), depth.Get()};
    ID3D11ShaderResourceView* none[2] = {};
    ID3D11UnorderedAccessView* noOut = nullptr;
    c11->CSSetShader(ref.land.Get(), nullptr, 0);
    c11->CSSetUnorderedAccessViews(0, 1, lm.uav.GetAddressOf(), nullptr);
    c11->CSSetShaderResources(1, 2, in);
    c11->Dispatch((view.w + 7) / 8, (view.h + 7) / 8, 1);
    c11->CSSetShaderResources(1, 2, none);
    c11->CSSetUnorderedAccessViews(0, 1, &noOut, nullptr);
    push = read11(pm.tex.Get(), 0, 4);
    land = read11(lm.tex.Get(), 0, 4);
    return !push.empty() && !land.empty();
}

// ---------------------------------------------------------------- both warps, one draw

float half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
    float v = exp == 0 ? std::ldexp((float)man, -24) : exp == 31 ? INFINITY : std::ldexp((float)(man | 1024), exp - 25);
    return sign ? -v : v;
}

struct Seen {
    bool drawn11 = false, drawn12 = false;
    float picture = 0;       // the largest difference, the target's units
    float push = 0;          // px
    uint64_t landWrong = 0;  // texels not equal
    float moved = 0;         // the largest difference of the D3D11 picture from the eye's image (that it isn't a copy)
    int debug = 0;
    uint64_t texels = 0;
};

// The largest difference of two images of `format`'s kind (float32 x4 or 8-bit x4).
float differ(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, DXGI_FORMAT view) {
    if (a.size() != b.size() || a.empty()) return 1e9f;
    float worst = 0;
    const bool bytes = view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || view == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (bytes) {
        for (size_t i = 0; i < a.size(); ++i) worst = std::max(worst, std::fabs((float)a[i] - (float)b[i]) / 255.0f);
        return worst;
    }
    const float *x = reinterpret_cast<const float*>(a.data()), *y = reinterpret_cast<const float*>(b.data());
    for (size_t i = 0; i < a.size() / 4; ++i) worst = std::max(worst, std::fabs(x[i] - y[i]));
    return worst;
}

// Eye `eye` of `e` moved by `fraction` on both, compared. `warp`: the D3D12 warp drawing (the controls' own).
Seen both(w12::Warp& warp, int eye, const EyeData& e, float fraction, bool d11Draws = true) {
    Seen s;
    // D3D11, the reference.
    w11::EyeSource a;
    a.colour = tex11(e.colour, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    a.x = e.x, a.y = e.y, a.slice = e.slice, a.w = e.w, a.h = e.h;
    std::memcpy(a.tan, e.tan, sizeof(a.tan));
    auto view11 = [](const ViewData& v, w11::ViewSource& to) {
        if (v.hasMotion) to.motion = srv11(v.motion);
        to.depth = srv11(v.depth);
        to.w = v.w, to.h = v.h;
        std::memcpy(to.unit, v.unit, sizeof(to.unit));
        std::memcpy(to.depthTerms, v.depthTerms, sizeof(to.depthTerms));
        std::memcpy(to.jitter, v.jitter, sizeof(to.jitter));
        std::memcpy(to.tan, v.tan, sizeof(to.tan));
        std::memcpy(to.prevTan, v.prevTan, sizeof(to.prevTan));
        std::memcpy(to.turn, v.turn, sizeof(to.turn));
        std::memcpy(to.prevTurn, v.prevTurn, sizeof(to.prevTurn));
        to.headInVectors = v.headInVectors;
    };
    view11(e.outer, a.outer);
    if (e.hasFocus) view11(e.focus, a.focus);
    a.hasFocus = e.hasFocus;
    a.feather = e.feather;
    a.pose = e.pose;
    a.before = e.before;
    std::memcpy(a.drift, e.drift, sizeof(a.drift));
    a.time = e.time;
    a.beforeTime = e.beforeTime;
    ComPtr<ID3D11Texture2D> t11 = tex11(e.target, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    if (d11Draws) s.drawn11 = w11::draw(c11.Get(), eye, a, t11.Get(), e.view, fraction);

    // D3D12.
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    w12::EyeSource b = eye12_of(e);
    ComPtr<ID3D12Resource> colour =
        tex12(e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ComPtr<ID3D12Resource> om = e.outer.hasMotion ? tex12(e.outer.motion, D3D12_RESOURCE_FLAG_NONE, rest) : nullptr,
                           od = tex12(e.outer.depth, D3D12_RESOURCE_FLAG_NONE, rest), fm, fd;
    if (e.hasFocus) {
        fm = tex12(e.focus.motion, D3D12_RESOURCE_FLAG_NONE, rest);
        fd = tex12(e.focus.depth, D3D12_RESOURCE_FLAG_NONE, rest);
    }
    b.colour = colour.Get();
    b.outer.motion = om.Get();
    b.outer.depth = od.Get();
    b.focus.motion = fm.Get();
    b.focus.depth = fd.Get();
    ComPtr<ID3D12Resource> t12 =
        tex12(e.target, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const uint64_t reducedBefore = warp.stats().focusReduced;
    const uint64_t value =
        run12([&](ID3D12GraphicsCommandList* l) { s.drawn12 = warp.draw(l, eye, b, t12.Get(), e.view, fraction); });
    warp.submitted(f12.Get(), value);
    const bool reduced = warp.stats().focusReduced > reducedBefore;

    if (s.drawn11 && s.drawn12) {
        for (UINT k = 0; k < e.target.slices; ++k) {
            const std::vector<uint8_t> p11 = read11(t11.Get(), k, e.target.texelBytes),
                                       p12 = read12(t12.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, k,
                                                    e.target.texelBytes);
            s.picture = std::max(s.picture, differ(p11, p12, e.view));
            if (k == e.slice && e.colour.w == e.target.w && e.colour.h == e.target.h)
                s.moved = std::max(s.moved, differ(p11, read11(a.colour.Get(), k, e.colour.texelBytes), e.view));
        }
        for (int v = 0; v < (e.hasFocus ? 2 : 1); ++v) {
            w12::MapView pm, lm, rm;
            const bool haveReduced = warp.map_for_tests(w12::MapKind::ReducedMotion, 0, rm);
            std::vector<uint8_t> push, land;
            if (!warp.map_for_tests(w12::MapKind::Push, v, pm) || !warp.map_for_tests(w12::MapKind::Land, v, lm) ||
                !ref_maps(e, v, fraction, reduced, haveReduced ? rm.w : 0, haveReduced ? rm.h : 0, push, land)) {
                s.push = 1e9f;
                continue;
            }
            const std::vector<uint8_t> p12 = read12(pm.texture, pm.state, 0, 4),
                                       l12map = read12(lm.texture, lm.state, 0, 4);
            if (p12.size() != push.size() || l12map.size() != land.size()) {
                s.push = 1e9f;
                continue;
            }
            const uint16_t *x = reinterpret_cast<const uint16_t*>(push.data()),
                           *y = reinterpret_cast<const uint16_t*>(p12.data());
            for (size_t i = 0; i < push.size() / 2; ++i)
                s.push = std::max(s.push, std::fabs(half_to_float(x[i]) - half_to_float(y[i])));
            const uint32_t *p = reinterpret_cast<const uint32_t*>(land.data()),
                           *q = reinterpret_cast<const uint32_t*>(l12map.data());
            for (size_t i = 0; i < land.size() / 4; ++i) s.landWrong += p[i] != q[i];
            s.texels += land.size() / 4;
        }
    }
    s.debug = debug_errors();
    return s;
}

bool same(const Seen& s) {
    return s.drawn11 && s.drawn12 && s.picture <= kPictureLimit && s.push <= kPushLimitPx && s.landWrong == 0 &&
           s.debug == 0;
}

// The gate's line for a scene's draws; with `control` the control's (must not be the same).
std::vector<Seen> scene;  // the current scene's draws
void gate(const char* name) {
    float picture = 0, push = 0, moved = 0;
    uint64_t land = 0, texels = 0;
    int debug = 0, drawn = 0;
    bool ok = !scene.empty();
    for (const Seen& s : scene) {
        picture = std::max(picture, s.picture);
        push = std::max(push, s.push);
        moved = std::max(moved, s.moved);
        land += s.landWrong;
        texels += s.texels;
        debug += s.debug;
        drawn += s.drawn11 && s.drawn12;
        ok &= same(s);
    }
    char what[512];
    std::snprintf(what, sizeof(what),
                  "%s gate %s: draws=%zu both_drawn=%d picture_max=%.6g push_max_px=%.6g land_wrong=%llu/%llu "
                  "debug_errors=%d moved_max=%.4g -> %s",
                  kName, name, scene.size(), drawn, picture, push, (unsigned long long)land, (unsigned long long)texels,
                  debug, moved, ok ? "PASS" : "CHECK (the D3D12 warp's picture or maps differ)");
    check(ok, what);
    scene.clear();
}
void control(const char* name, const char* fault, const std::vector<Seen>& seen) {
    bool differs = false;
    float picture = 0, push = 0;
    uint64_t land = 0;
    int debug = 0;
    for (const Seen& s : seen) {
        differs |= !same(s);
        picture = std::max(picture, s.picture);
        push = std::max(push, s.push);
        land += s.landWrong;
        debug += s.debug;
    }
    char what[512];
    std::snprintf(
        what, sizeof(what),
        "%s gate %s control: fault=%s picture_max=%.6g push_max_px=%.6g land_wrong=%llu debug_errors=%d -> %s", kName,
        name, fault, picture, push, (unsigned long long)land, debug,
        differs ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(differs, what);
}

}  // namespace
