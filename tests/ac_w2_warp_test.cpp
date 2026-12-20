// Assetto Corsa's mod (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks, stage
// W2 (mod 0.5.0, ac_w2=1): a synthetic frame of the game's shape with a real off-axis camera (cbCamera's projection at
// +64, the eyes' edges as this headset's, mirrored), drawn right eye first (as OpenComposite's eye order can be): per
// eye three planes into the eye-size multisampled scene colour and depth (one plane's pixel shader reads SV_Position: a
// screen-space effect), the post (a resolve, then the final: a per-channel tone curve and an off-centre vignette into the
// eye-size 8-bit final), and the final copied into the "swapchain image" of its view (OpenComposite's copy). The core's
// compose is played as the layer plays it (qvfr_note_views before each frame; after it qvfr_take_frame and
// qvfr_views_atlas_rects inside a hook bypass). Checked:
//  - the eye order learned from the copies (the first frame refused, then composed every frame but an A/B one);
//  - the record: each view's eye edges and the focus box centred on its axis, 0.35 of its tangents;
//  - the focus view's GEOMETRY: the room's scene colour (resolved after the session) against a reference render of the
//    scene with the focus view's own projection (the sub-frustum) into a texture of the focus view's size, the
//    screen-space plane by the eye pixel each focus pixel shows;
//  - the TRANSFER: the atlas's focus picture against the reference render put through the same synthetic post (the
//    vignette at the eye position each focus pixel shows), within a few 8-bit steps; with ac_w2_residual=0 the error is
//    larger (the vignette is what the residual carries);
//  - the atlas's eyes: the submitted images, byte for byte;
//  - the log: the geometry, the projection check MATCH, the compares PASS, the census, ac_save's pictures, the verdict
//    PASS after 600 scene frames.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/game.h"
#include "games/ac/mod_w2_logic.h"
#include "layer/views4_internal.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/plugin_adapter.h"
#include "quad/d3d11_compositor.h"
#include "quad/helmet.h"
#include "quad/views4_layout.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kShaders[] = R"(
cbuffer Camera : register(b0) { float4 cam[20]; };
cbuffer Obj : register(b1) { float4 rectXY; float4 zTone; };
struct V { float4 pos : SV_Position; float2 world : TEXCOORD0; };
V VsPlane(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1)};
    float2 t = c[id];
    float x = lerp(rectXY.x, rectXY.z, t.x), y = lerp(rectXY.y, rectXY.w, t.y), z = zTone.x;
    float n = cam[13].x, f = cam[13].y;
    V v;
    v.pos = float4(cam[4].x * x + cam[4].z * z, cam[5].y * y + cam[5].z * z, f / (f - n) * z - n * f / (f - n), z);
    v.world = float2(x, y);
    return v;
}
float4 PsPlane(V v) : SV_Target {
    float s = 0.5 + 0.5 * sin(v.world.x * 9 + zTone.z) * cos(v.world.y * 7 - zTone.z);
    return float4(s * 2.0 + 0.05, s * 1.2 + 0.1, (1 - s) * 1.5 + 0.02, 1) * zTone.y;
}
// A screen-space effect: its colour by the eye pixel (SV_Position over the screen size at +224).
float4 PsScreen(V v) : SV_Target {
    float2 uv = v.pos.xy / cam[14].xy;
    return float4(uv.x * 3, uv.y * 2, 0.5, 1);
}
// The reference's: the eye pixel a focus pixel shows (map.xy + p * map.zw).
cbuffer RefMap : register(b2) { float4 map; };
float4 PsScreenRef(V v) : SV_Target {
    float2 uv = (map.xy + v.pos.xy * map.zw) / cam[14].xy;
    return float4(uv.x * 3, uv.y * 2, 0.5, 1);
}
float4 VsFull(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
Texture2DMS<float4> sceneMs : register(t0);
float4 PsResolve(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy);
    float4 c = 0;
    for (int s = 0; s < 4; ++s)
        c += sceneMs.Load(q, s);
    return c * 0.25;
}
Texture2D<float4> res : register(t0);
float3 Tone(float3 c) { float3 s = float3(1, 0.9, 0.75); return pow(s * c / (1 + s * c), 1 / 2.2); }
float4 PsFinal(float4 p : SV_Position) : SV_Target {
    float3 c = res.Load(int3(p.xy, 0)).rgb;
    float2 d = p.xy / cam[14].xy - float2(0.2, 0.3);
    return float4(Tone(c) * (1 - 1.2 * dot(d, d)), 1);
}
// issue 126: the same with a strong green glow added over a disc (map: its centre in eye pixels, its radius, the
// glow): an emissive light's glare over a quarter of the focus box.
float4 PsFinalGlow(float4 p : SV_Position) : SV_Target {
    float4 o = PsFinal(p);
    o.g = saturate(o.g + map.w * saturate((map.z - length(p.xy - map.xy)) / 4));
    return o;
}
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_w2", nullptr, nullptr, entry, profile, 0, 0, &code, &errors))) {
        if (errors)
            std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

// The views' edges (tangents left, right, up, down): view 0 the left eye, view 1 mirrored.
constexpr float kEye[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
constexpr float kNear = 0.05f, kFar = 5000.0f;
// The planes: x0, y0, x1, y1, z, tone, seed; the last drawn by PsScreen.
constexpr float kPlanes[3][7] = {{-4, -4, 4, 4, 2.5f, 1.0f, 0.3f},
                                 {-0.35f, -0.3f, 0.25f, 0.2f, 1.2f, 1.4f, 1.7f},
                                 {0.05f, -0.15f, 0.4f, 0.35f, 1.6f, 1.0f, 0.0f}};

// cbCamera (320 bytes) for edges `e` on a screen of w x h.
void camera_for(const float (&e)[4], float w, float h, float (&cam)[80]) {
    std::memset(cam, 0, sizeof(cam));
    cam[16] = 2 / (e[1] - e[0]);
    cam[18] = -(e[1] + e[0]) / (e[1] - e[0]);
    cam[21] = 2 / (e[2] - e[3]);
    cam[22] = -(e[2] + e[3]) / (e[2] - e[3]);
    cam[52] = kNear;
    cam[53] = kFar;
    cam[56] = w;
    cam[57] = h;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

struct Gpu {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    ComPtr<ID3D11VertexShader> planeVs, fullVs;
    ComPtr<ID3D11PixelShader> planePs, screenPs, screenRefPs, resolvePs, finalPs, finalGlowPs;
    ComPtr<ID3D11Buffer> camera, obj, refMap;
    bool make() {
        const auto pv = compile("VsPlane", "vs_5_0"), fv = compile("VsFull", "vs_5_0"), pp = compile("PsPlane", "ps_5_0"),
                   sp = compile("PsScreen", "ps_5_0"), sr = compile("PsScreenRef", "ps_5_0"),
                   rp = compile("PsResolve", "ps_5_0"), fp = compile("PsFinal", "ps_5_0"),
                   gp = compile("PsFinalGlow", "ps_5_0");
        if (pv.empty() || fv.empty() || pp.empty() || sp.empty() || sr.empty() || rp.empty() || fp.empty() ||
            gp.empty())
            return false;
        D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC ob = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC rb = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        return SUCCEEDED(d->CreateVertexShader(pv.data(), pv.size(), nullptr, &planeVs)) &&
               SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
               SUCCEEDED(d->CreatePixelShader(pp.data(), pp.size(), nullptr, &planePs)) &&
               SUCCEEDED(d->CreatePixelShader(sp.data(), sp.size(), nullptr, &screenPs)) &&
               SUCCEEDED(d->CreatePixelShader(sr.data(), sr.size(), nullptr, &screenRefPs)) &&
               SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
               SUCCEEDED(d->CreatePixelShader(fp.data(), fp.size(), nullptr, &finalPs)) &&
               SUCCEEDED(d->CreatePixelShader(gp.data(), gp.size(), nullptr, &finalGlowPs)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &obj)) &&
               SUCCEEDED(d->CreateBuffer(&rb, nullptr, &refMap));
    }
    bool texture(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t));
    }
    // The three planes with camera `cam` into the bound targets (`ref`: the screen plane by the reference's shader).
    void planes(const float (&cam)[80], bool ref) {
        c->UpdateSubresource(camera.Get(), 0, nullptr, cam, 0, 0);
        ID3D11Buffer* cbs[3] = {camera.Get(), obj.Get(), refMap.Get()};
        c->VSSetConstantBuffers(0, 2, cbs);
        c->PSSetConstantBuffers(0, 3, cbs);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(planeVs.Get(), nullptr, 0);
        for (int i = 0; i < 3; ++i) {
            const float o[8] = {kPlanes[i][0], kPlanes[i][1], kPlanes[i][2], kPlanes[i][3],
                                kPlanes[i][4], kPlanes[i][5], kPlanes[i][6], 0};
            c->UpdateSubresource(obj.Get(), 0, nullptr, o, 0, 0);
            c->PSSetShader(i < 2 ? planePs.Get() : ref ? screenRefPs.Get() : screenPs.Get(), nullptr, 0);
            c->Draw(6, 0);
        }
    }
    std::vector<uint8_t> read(ID3D11Texture2D* t, UINT bpp, UINT& w, UINT& h) {
        D3D11_TEXTURE2D_DESC td = {};
        t->GetDesc(&td);
        w = td.Width;
        h = td.Height;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> s;
        std::vector<uint8_t> px;
        if (FAILED(d->CreateTexture2D(&td, nullptr, &s)))
            return px;
        c->CopyResource(s.Get(), t);
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return px;
        px.resize(static_cast<size_t>(td.Width) * td.Height * bpp);
        for (UINT y = 0; y < td.Height; ++y)
            std::memcpy(px.data() + static_cast<size_t>(y) * td.Width * bpp, static_cast<uint8_t*>(m.pData) + y * m.RowPitch,
                        static_cast<size_t>(td.Width) * bpp);
        c->Unmap(s.Get(), 0);
        return px;
    }
};

// The game: the eyes drawn right eye first (its eye 0 is view 1).
struct Game {
    Gpu* g = nullptr;
    UINT W = 0, H = 0;
    int viewOf[2] = {1, 0};
    ComPtr<ID3D11Texture2D> scene, depth, resolve, finalTex[2], swap[2][3];
    ComPtr<ID3D11RenderTargetView> sceneRtv, resolveRtv, finalRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resolveSrv;
    int frames = 0;
    bool glow = false;  // issue 126: the final with PsFinalGlow
    // 0.9.26: Varjo's runtime (the submitted images black once released) and a game that writes its final again after
    // OpenComposite's copy (a clear the hooks see).
    bool varjo = false, rewrite = false;
    ComPtr<ID3D11Texture2D> released, submitted[2];
    ComPtr<ID3D11RenderTargetView> releasedRtv;
    // The runtime takes the released images: what was submitted kept for the checks, then each image black (the
    // caller holds a hook bypass: none of this is the game's).
    void release_to_runtime() {
        ID3D11DeviceContext* c = g->c;
        if (!released) {
            const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (!g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, released) ||
                !g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, submitted[0]) ||
                !g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, submitted[1]) ||
                FAILED(g->d->CreateRenderTargetView(released.Get(), nullptr, &releasedRtv)))
                return;
            const float zero[4] = {0, 0, 0, 0};
            c->ClearRenderTargetView(releasedRtv.Get(), zero);
        }
        for (int v = 0; v < 2; ++v) {
            ID3D11Texture2D* s = swap[v][(frames - 1) % 3].Get();
            c->CopyResource(submitted[v].Get(), s);
            c->CopyResource(s, released.Get());
        }
    }
    bool make() {
        ID3D11Device* d = g->d;
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, resolve) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1]);
        for (int v = 0; v < 2; ++v)
            for (int i = 0; i < 3; ++i)
                ok = ok && g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, swap[v][i]);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        return ok && SUCCEEDED(d->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
               SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
               SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(resolve.Get(), nullptr, &resolveRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(resolve.Get(), nullptr, &resolveSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[0].Get(), nullptr, &finalRtv[0])) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[1].Get(), nullptr, &finalRtv[1]));
    }
    void viewport() {
        const D3D11_VIEWPORT v = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        g->c->RSSetViewports(1, &v);
    }
    int image() const { return frames % 3; }
    void frame() {
        ID3D11DeviceContext* c = g->c;
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[2] = {};
        for (int eye = 0; eye < 2; ++eye) {
            float cam[80];
            camera_for(kEye[viewOf[eye]], static_cast<float>(W), static_cast<float>(H), cam);
            ID3D11RenderTargetView* r = sceneRtv.Get();
            c->OMSetRenderTargets(1, &r, dsv.Get());
            viewport();
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            g->planes(cam, false);
            // The post: the resolve, then the final.
            r = resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->fullVs.Get(), nullptr, 0);
            c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* s = sceneSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            r = finalRtv[eye].Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            if (glow) {  // the disc over the left half of the focus box (centred on the view axis, 0.735 tangents wide)
                const float* e = kEye[viewOf[eye]];
                const float bw = 0.735f / (e[1] - e[0]) * W, bh = 0.735f / (e[2] - e[3]) * H;
                const float map[4] = {-e[0] / (e[1] - e[0]) * W - 0.25f * bw, e[2] / (e[2] - e[3]) * H,
                                      0.28f * std::sqrt(bw * bh), 0.4f};
                c->UpdateSubresource(g->refMap.Get(), 0, nullptr, map, 0, 0);
            }
            c->PSSetShader(glow ? g->finalGlowPs.Get() : g->finalPs.Get(), nullptr, 0);
            s = resolveSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            // OpenComposite's submit: the eye's final into its view's swapchain image.
            c->CopyResource(swap[viewOf[eye]][image()].Get(), finalTex[eye].Get());
        }
        if (rewrite) {  // (after both copies: the finals no longer what was submitted)
            const float magenta[4] = {1, 0, 1, 1};
            for (int eye = 0; eye < 2; ++eye) c->ClearRenderTargetView(finalRtv[eye].Get(), magenta);
        }
        ++frames;
    }
};

std::string log_text() { return read_text(simqvfr::log_file()); }

// ac_w2_monotone (recon: ac/pure-exposure): the shaders' Isotonic (mod_w2_logic.h kW2IsotonicHlsl, the code Curve and
// CurveQ run) on WARP against the CPU's w2_isotonic, over curves with dips, flats and noise: the same within rounding.
void isotonic_parity() {
    const auto need = [](bool ok, const char* what) {
        check(ok, what);
        return ok;
    };
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    if (!need(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                          nullptr, &c)),
              "the monotone curves' parity: a WARP device"))
        return;
    const std::string src = std::string(acmod::kW2IsotonicHlsl) + R"(
Buffer<float> inCurve : register(t0);
RWBuffer<float> outCurve : register(u0);
[numthreads(BINS, 1, 1)]
void Main(uint3 gid : SV_GroupID, uint b : SV_GroupIndex) {
    gv[b] = inCurve[gid.x * BINS + b];
    GroupMemoryBarrierWithGroupSync();
    if (b == 0)
        Isotonic();
    GroupMemoryBarrierWithGroupSync();
    outCurve[gid.x * BINS + b] = gv[b];
}
)";
    ComPtr<ID3DBlob> code, errors;
    const bool compiled = SUCCEEDED(
        D3DCompile(src.data(), src.size(), "ac_w2_isotonic", nullptr, nullptr, "Main", "cs_5_0", 0, 0, &code, &errors));
    if (!compiled && errors) std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    ComPtr<ID3D11ComputeShader> cs;
    if (!need(compiled &&
                  SUCCEEDED(d->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs)),
              "the monotone curves' parity: Isotonic compiles"))
        return;
    constexpr int kCurves = 16, n = kCurves * acmod::kW2Bins;
    std::vector<float> in(n);
    uint32_t seed = 7;
    const auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>(seed >> 8) / 16777216.0f;
    };
    for (int k = 0; k < kCurves; ++k)
        for (int b = 0; b < acmod::kW2Bins; ++b) {
            const float t = static_cast<float>(b) / (acmod::kW2Bins - 1);
            float v = k == 0 ? t : k == 1 ? 1 - t : k == 2 ? 0.5f : t + (rnd() - 0.5f) * 0.02f * static_cast<float>(k);
            if (k >= 8 && b >= 20 && b < 30) v -= 0.3f * rnd();  // (a channel bent down over a bright sky's bins)
            in[k * acmod::kW2Bins + b] = std::clamp(v, 0.0f, 1.0f);
        }
    const D3D11_BUFFER_DESC bd = {
        n * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA init = {in.data(), 0, 0};
    ComPtr<ID3D11Buffer> bin, bout, staging;
    D3D11_BUFFER_DESC sd = bd;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_SHADER_RESOURCE_VIEW_DESC srd = {};
    srd.Format = DXGI_FORMAT_R32_FLOAT;
    srd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srd.Buffer.NumElements = n;
    D3D11_UNORDERED_ACCESS_VIEW_DESC urd = {};
    urd.Format = DXGI_FORMAT_R32_FLOAT;
    urd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    urd.Buffer.NumElements = n;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (!need(SUCCEEDED(d->CreateBuffer(&bd, &init, &bin)) && SUCCEEDED(d->CreateBuffer(&bd, nullptr, &bout)) &&
                  SUCCEEDED(d->CreateBuffer(&sd, nullptr, &staging)) &&
                  SUCCEEDED(d->CreateShaderResourceView(bin.Get(), &srd, &srv)) &&
                  SUCCEEDED(d->CreateUnorderedAccessView(bout.Get(), &urd, &uav)),
              "the monotone curves' parity: its buffers"))
        return;
    c->CSSetShader(cs.Get(), nullptr, 0);
    c->CSSetShaderResources(0, 1, srv.GetAddressOf());
    c->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    c->Dispatch(kCurves, 1, 1);
    c->CopyResource(staging.Get(), bout.Get());
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (!need(SUCCEEDED(c->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)), "the monotone curves' parity: read back"))
        return;
    std::vector<float> gpu(static_cast<const float*>(m.pData), static_cast<const float*>(m.pData) + n);
    c->Unmap(staging.Get(), 0);
    double worst = 0;
    int changed = 0;
    bool up = true;
    for (int k = 0; k < kCurves; ++k) {
        float cpu[acmod::kW2Bins];
        std::copy(in.begin() + k * acmod::kW2Bins, in.begin() + (k + 1) * acmod::kW2Bins, cpu);
        acmod::w2_isotonic(cpu);
        bool moved = false;
        for (int b = 0; b < acmod::kW2Bins; ++b) {
            worst = std::max(worst, static_cast<double>(std::fabs(gpu[k * acmod::kW2Bins + b] - cpu[b])));
            up = up && (b == 0 || gpu[k * acmod::kW2Bins + b] >= gpu[k * acmod::kW2Bins + b - 1]);
            moved = moved || cpu[b] != in[k * acmod::kW2Bins + b];
        }
        changed += moved ? 1 : 0;
    }
    char what[256];
    std::snprintf(what, sizeof(what), "ac_w2 gate monotone: curves=%d changed=%d worst_gpu_cpu=%.2e non_decreasing=%s",
                  kCurves, changed, worst, up ? "yes" : "NO");
    check(worst < 1e-5 && up && changed >= 8 && changed < kCurves, what);
    // The control: the input's own bent curves aren't non-decreasing (the check above can fail).
    bool inUp = true;
    for (int k = 8; k < kCurves; ++k)
        for (int b = 1; b < acmod::kW2Bins; ++b)
            inUp = inUp && in[k * acmod::kW2Bins + b] >= in[k * acmod::kW2Bins + b - 1];
    check(!inUp, "ac_w2 gate monotone control: the bent input curves are not non-decreasing -> FAIL as it must");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    isotonic_parity();
    const std::wstring ini = temp_path(L"simqvfr-ac-w2-warp-test.ini");
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2", L"1", ini.c_str());
    // 0.9.0: W2 alone (the shipped defaults add W3..W5), with its self-checks and its A/B as before.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_checks", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2_ab", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_probe_at", L"20", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_save", L"1", ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    const size_t logStart = log_text().size();
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/')
            ch = L'\\';
    std::string why;
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!a)
        return test_result();
    a->instance_created(ini.c_str(), L"views4");
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.focusFraction = 0.35;
    start.focusFractionY = 0.35;
    start.ini = ini.c_str();
    check(a->qvfr_start(start), "QVFR started (W2)");
    // The periphery at 50% of an 800x640 eye: the focus view 280x224 (35%), the room 296 (the focus view and the margin).
    const UINT W = 400, H = 320;
    a->views_offered(W, H);
    const SqvfrHost& host = simqvfr::mod_api::host_table();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &context)),
          "a WARP device (hooked from its creation by the multi-view service)");
    if (!device)
        return test_result();
    a->d3d11_session(device.Get());
    a->session_destroyed();
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    check(host.d3d11_hooks_installed() == 1, "the session's hooks in");
    Gpu gpu;
    gpu.d = device.Get();
    gpu.c = context.Get();
    check(gpu.make(), "the game's shaders");
    Game game;
    game.g = &gpu;
    game.W = W;
    game.H = H;
    check(game.make(), "the game's targets (made after the rule was armed)");

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    for (int v = 0; v < 2; ++v) {
        views[v].pose.orientation.w = 1;
        views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
    }
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    ID3D11Texture2D* atlas = nullptr;
    float uv[4][4] = {};
    simqvfr::Views4Frame record{};
    int composed = 0, refused = 0, recorded = 0;
    const auto run = [&](Game& gm, int frames) {
        for (int f = 0; f < frames; ++f) {
            a->qvfr_note_views(views, 2);
            gm.frame();
            a->frame_end();
            host.d3d11_hooks_bypass(1);  // (the layer composes inside one)
            if (gm.varjo) gm.release_to_runtime();
            simqvfr::Views4Frame r{};
            const bool rec = a->qvfr_take_frame(r);
            ID3D11Texture2D* const eyes[2] = {gm.swap[0][(gm.frames - 1) % 3].Get(), gm.swap[1][(gm.frames - 1) % 3].Get()};
            float u[4][4] = {};
            ID3D11Texture2D* t = a->qvfr_views_atlas_rects(eyes, rects, u);
            host.d3d11_hooks_bypass(0);
            recorded += rec ? 1 : 0;
            if (t) {
                ++composed;
                atlas = t;
                record = r;
                std::memcpy(uv, u, sizeof(uv));
            } else {
                ++refused;
            }
        }
    };
    run(game, 620);
    char what[512];
    std::snprintf(what, sizeof(what), "620 frames: %d composed, %d not (the first: the eye order learned), %d records", composed,
                  refused, recorded);
    check(composed >= 615 && refused >= 1 && refused <= 3, what);
    // The record: view v's eye edges and its focus box, centred on the view axis, 0.35 of its tangents.
    {
        bool ok = true;
        for (int v = 0; v < 2; ++v) {
            for (int i = 0; i < 4; ++i)
                ok = ok && close_to(record.outerTan[v][i], kEye[v][i], 1e-5);
            ok = ok && close_to(record.focusTan[v][0], -0.3675, 1e-4) && close_to(record.focusTan[v][1], 0.3675, 1e-4) &&
                 close_to(record.focusTan[v][2], 0.3675, 1e-4) && close_to(record.focusTan[v][3], -0.3675, 1e-4) &&
                 record.turn[v].w == 1;
        }
        check(ok, "the record: each view's own edges, the focus box centred on its axis (0.35 of its tangents)");
        // The atlas: 800x640 (two eye cells across, two down), the focus pictures under the eyes.
        check(atlas && close_to(uv[1][0], 0.5, 1e-6) && close_to(uv[2][1], 0.5, 1e-6) && close_to(uv[2][2], 280.0 / 800, 1e-6) &&
                  close_to(uv[3][3], 224.0 / 640, 1e-6),
              "the atlas's regions: the eyes on top, each focus picture (280x224) under its eye");
    }
    // GameFeatures (2026-12-09): the core's composition of this atlas as the layer composes Assetto Corsa's frames
    // (views4_d3d11.cpp v4d3d11_compose: separate views, each view's region from qvfr_views_atlas_rects, views4_eye from
    // the live settings, views4_helmet_eye): [quad] sharpen_percent reaches the compose shader (the focus box changes,
    // the periphery outside it doesn't), and the helmet's built-in look is drawn (the eye's corners change, the box
    // doesn't).
    {
        namespace layer = simqvfr::layer;
        host.d3d11_hooks_bypass(1);  // (the layer composes inside one)
        simqvfr::D3D11Compositor compositor;
        const UINT OW = 800, OH = 640;  // the native eye (the periphery at 50%: the eyes 400x320)
        ComPtr<ID3D11Texture2D> out;
        D3D11_TEXTURE2D_DESC od = {2 * OW, OH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        check(compositor.initialize(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) &&
                  SUCCEEDED(device->CreateTexture2D(&od, nullptr, &out)),
              "composition: the core's D3D11 compositor and an output of two native eyes");
        const auto source = [&](int view, float (&r)[4]) { std::memcpy(r, uv[view], sizeof(r)); };
        const uint32_t nativeW = layer::quad.nativeW, nativeH = layer::quad.nativeH;
        layer::quad.nativeW = OW;
        layer::quad.nativeH = OH;
        const auto compose = [&](int sharpen, bool helmetOn) {
            layer::experiment.sharpen = sharpen;
            simqvfr::HelmetSettings helmet;
            helmet.on = helmetOn;
            layer::V4Helmet h = layer::views4_helmet_start(helmet);
            layer::OutputDensity density;
            simqvfr::EyeComposition eyes[2] = {};
            for (int e = 0; e < 2; ++e) {
                layer::views4_eye(record, e, source, eyes[e]);
                XrFovf fov;
                XrExtent2Di extent;
                layer::views4_helmet_eye(helmet, h, e, eyes[e], fov, extent, density, 0.0);
            }
            UINT w = 0, hh = 0;
            std::vector<uint8_t> px;
            if (compositor.compose(atlas, out.Get(), eyes))
                px = gpu.read(out.Get(), 4, w, hh);
            return std::make_pair(px, eyes[0].sharpness);
        };
        const auto plain = compose(0, false), sharp = compose(100, false), helmeted = compose(0, true);
        layer::experiment.sharpen = 0;
        layer::quad.nativeW = nativeW;
        layer::quad.nativeH = nativeH;
        host.d3d11_hooks_bypass(0);
        // Each eye's focus box, inside its feather (the box centred on the view's axis, 0.35 of its tangents), and the
        // periphery: its top rows, well outside the box and the helmet's rim.
        double boxDiff = 0, outsideDiff = 0, cornerDiff = 0, boxHelmetDiff = 0;
        const size_t expected = static_cast<size_t>(2 * OW) * OH * 4;
        const bool read = plain.first.size() == expected && sharp.first.size() == expected && helmeted.first.size() == expected;
        for (int e = 0; read && e < 2; ++e) {
            const float* t = kEye[e];
            const int cx = static_cast<int>(e * OW + (0 - t[0]) / (t[1] - t[0]) * OW), cy = static_cast<int>(t[2] / (t[2] - t[3]) * OH);
            const int hw = static_cast<int>(0.3675f / (t[1] - t[0]) * OW * 0.7f), hh = static_cast<int>(0.3675f / (t[2] - t[3]) * OH * 0.7f);
            for (int y = 0; y < static_cast<int>(OH); ++y)
                for (int x = static_cast<int>(e * OW); x < static_cast<int>((e + 1) * OW); ++x) {
                    const size_t i = (static_cast<size_t>(y) * 2 * OW + x) * 4;
                    int d = 0, dh = 0;
                    for (int ch = 0; ch < 3; ++ch) {
                        d += std::abs(int(sharp.first[i + ch]) - int(plain.first[i + ch]));
                        dh += std::abs(int(helmeted.first[i + ch]) - int(plain.first[i + ch]));
                    }
                    const bool inBox = std::abs(x - cx) < hw && std::abs(y - cy) < hh;
                    if (inBox) {
                        boxDiff += d;
                        boxHelmetDiff += dh;
                    } else if (y < static_cast<int>(OH) / 8 && std::abs(x - cx) < static_cast<int>(OW) / 4) {
                        outsideDiff += d;
                    }
                    if (y < 24 && (x - static_cast<int>(e * OW) < 24 || static_cast<int>((e + 1) * OW) - x <= 24))
                        cornerDiff += dh;
                }
        }
        std::snprintf(what, sizeof(what),
                      "composition: sharpening 100%% (sharpness %.2f) changes the focus box (%.0f) and not the periphery "
                      "(%.0f); the helmet changes the eye's corners (%.0f), not the box (%.0f)",
                      sharp.second, boxDiff, outsideDiff, cornerDiff, boxHelmetDiff);
        check(read && sharp.second == 1.0f && plain.second == 0.0f && boxDiff > 1000 && outsideDiff == 0 &&
                  cornerDiff > 1000 && boxHelmetDiff == 0,
              what);
    }
    // The focus picture's geometry and look, view 0 (the game's eye 1, drawn last: the room holds it now).
    UINT aw = 0, ah = 0;
    const std::vector<uint8_t> atlasPx = gpu.read(atlas, 4, aw, ah);
    const int v = 0;
    const float* e = kEye[v];
    const float fL = -0.3675f, fR = 0.3675f, fU = 0.3675f, fD = -0.3675f;
    const float Fx = (fL - e[0]) / (e[1] - e[0]) * W, Fy = (e[2] - fU) / (e[2] - e[3]) * H;
    const float Fw = (fR - fL) / (e[1] - e[0]) * W, Fh = (fU - fD) / (e[2] - e[3]) * H;
    const UINT FW = 280, FH = 224, RX = W + 8;  // the focus viewport at RX,0 in the room
    // The reference: the scene with the focus view's own projection, into a 280x224 multisampled target, resolved.
    std::vector<float> ref(static_cast<size_t>(FW) * FH * 3);
    {
        ComPtr<ID3D11Texture2D> rc, rd, rr;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11DepthStencilView> dv;
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        const bool ok = gpu.texture(FW, FH, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, D3D11_BIND_RENDER_TARGET, rc) &&
                        gpu.texture(FW, FH, DXGI_FORMAT_D32_FLOAT, 4, D3D11_BIND_DEPTH_STENCIL, rd) &&
                        gpu.texture(FW, FH, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 0, rr) &&
                        SUCCEEDED(device->CreateRenderTargetView(rc.Get(), nullptr, &rtv)) &&
                        SUCCEEDED(device->CreateDepthStencilView(rd.Get(), &dd, &dv));
        check(ok, "the reference's targets");
        const float focusEdges[4] = {fL, fR, fU, fD};
        float cam[80];
        camera_for(focusEdges, static_cast<float>(W), static_cast<float>(H), cam);  // (the eye's screen size: +224)
        const float map[4] = {Fx, Fy, Fw / FW, Fh / FH};
        context->UpdateSubresource(gpu.refMap.Get(), 0, nullptr, map, 0, 0);
        const float black[4] = {0, 0, 0, 0};
        ID3D11RenderTargetView* r = rtv.Get();
        context->OMSetRenderTargets(1, &r, dv.Get());
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(FW), static_cast<float>(FH), 0, 1};
        context->RSSetViewports(1, &vp);
        context->ClearDepthStencilView(dv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        context->ClearRenderTargetView(rtv.Get(), black);
        gpu.planes(cam, true);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->ResolveSubresource(rr.Get(), 0, rc.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
        UINT w = 0, h = 0;
        const std::vector<uint8_t> px = gpu.read(rr.Get(), 8, w, h);
        for (size_t i = 0; i < ref.size() && px.size() >= ref.size() / 3 * 8; ++i) {
            const size_t p = i / 3, ch = i % 3;
            uint16_t hv;
            std::memcpy(&hv, px.data() + p * 8 + ch * 2, 2);
            ref[i] = half_to_float(hv);
        }
    }
    {
        double m = 0;
        for (float x : ref)
            m += x;
        m /= ref.empty() ? 1 : static_cast<double>(ref.size());
        std::snprintf(what, sizeof(what), "the reference isn't empty (its mean value %.3f)", m);
        check(m > 0.2, what);
    }
    const size_t logMain = log_text().size();
    a->session_destroyed();
    // Geometry: the room's scene colour (the widened target resolved whole) at the focus viewport against the reference.
    {
        D3D11_TEXTURE2D_DESC td = {W + 296, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_SHADER_RESOURCE, 0, 0};
        ComPtr<ID3D11Texture2D> flat;
        check(SUCCEEDED(device->CreateTexture2D(&td, nullptr, &flat)), "a texture of the widened target's real size");
        context->ResolveSubresource(flat.Get(), 0, game.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
        UINT w = 0, h = 0;
        const std::vector<uint8_t> px = gpu.read(flat.Get(), 8, w, h);
        size_t off = 0, n = 0;
        double sum = 0, worst = 0;
        for (UINT y = 0; y < FH && !px.empty(); ++y)
            for (UINT x = 0; x < FW; ++x)
                for (UINT ch = 0; ch < 3; ++ch) {
                    uint16_t hv;
                    std::memcpy(&hv, px.data() + ((static_cast<size_t>(y) * w + RX + x) * 8 + ch * 2), 2);
                    const float room = half_to_float(hv), want = ref[(static_cast<size_t>(y) * FW + x) * 3 + ch];
                    const double d = std::fabs(room - want);
                    sum += d;
                    worst = std::fmax(worst, d);
                    off += d > 0.02 * std::fmax(1.0f, std::fabs(want)) ? 1 : 0;
                    ++n;
                }
        std::snprintf(what, sizeof(what), "the focus view's geometry: the room at 408,0 280x224 against the scene drawn "
                                          "with the focus view's own projection: %zu of %zu values off by more than 2%% "
                                          "(mean %.5f, worst %.4f)",
                      off, n, n ? sum / n : 0.0, worst);
        check(n && off <= n / 200 && sum / n < 0.005, what);
    }
    // The transfer: the atlas's focus picture (view 0) against the reference through the game's post (the vignette at the
    // eye position each focus pixel shows).
    const auto expected = [&](UINT x, UINT y, int ch) {
        const float* c = &ref[(static_cast<size_t>(y) * FW + x) * 3];
        const float s[3] = {1, 0.9f, 0.75f};
        const float t = std::pow(s[ch] * c[ch] / (1 + s[ch] * c[ch]), 1 / 2.2f);
        const float ex = (Fx + (x + 0.5f) * Fw / FW) / W - 0.2f, ey = (Fy + (y + 0.5f) * Fh / FH) / H - 0.3f;
        return std::clamp(t * (1 - 1.2f * (ex * ex + ey * ey)), 0.0f, 1.0f);
    };
    const auto transfer_error = [&](const std::vector<uint8_t>& px, UINT stride, double& mean, double& p99) {
        std::vector<double> errs;
        for (UINT y = 0; y < FH; ++y)
            for (UINT x = 0; x < FW; ++x)
                for (int ch = 0; ch < 3; ++ch) {
                    const size_t at = (static_cast<size_t>(H + y) * stride + x) * 4 + ch;  // view 0's focus cell
                    errs.push_back(std::fabs(px[at] / 255.0 - expected(x, y, ch)));
                }
        double s = 0;
        for (double d : errs)
            s += d;
        mean = errs.empty() ? 1 : s / errs.size();
        std::sort(errs.begin(), errs.end());
        p99 = errs.empty() ? 1 : errs[errs.size() * 99 / 100];
    };
    double mean = 1, p99 = 1;
    if (atlasPx.size() == static_cast<size_t>(aw) * ah * 4 && aw == 2 * W && ah == 2 * H)
        transfer_error(atlasPx, aw, mean, p99);
    std::snprintf(what, sizeof(what), "the transfer: the focus picture against the scene drawn with the focus projection "
                                      "through the game's post: mean %.2f, 99th percentile %.2f 8-bit steps",
                  mean * 255, p99 * 255);
    check(mean * 255 < 2.5 && p99 * 255 < 10, what);
    // The atlas's eyes: the submitted images (view 0's image's bytes at 0,0).
    {
        UINT sw = 0, sh = 0;
        const std::vector<uint8_t> s0 = gpu.read(game.swap[0][(game.frames - 1) % 3].Get(), 4, sw, sh);
        size_t differ = 0;
        for (UINT y = 0; y < H && !s0.empty(); ++y)
            for (UINT x = 0; x < W * 4; ++x)
                differ += s0[static_cast<size_t>(y) * W * 4 + x] != atlasPx[static_cast<size_t>(y) * aw * 4 + x];
        std::snprintf(what, sizeof(what), "the atlas's eye 0 is the submitted image: %zu bytes differ", differ);
        check(!s0.empty() && differ == 0, what);
    }
    // 0.9.26, the eyes' source: the atlas reads each eye from the game's own final through OpenComposite's copy, so a
    // runtime that blackens the released swapchain images (Varjo's) doesn't blacken the headset.
    {
        const std::string firstRun = log_text().substr(logStart);
        check(firstRun.find("W2: the atlas copied from the game's own eye images (not the released swapchain images): "
                            "direct") != std::string::npos &&
                  firstRun.find("OpenComposite's copy: CopyResource of the game's 400x320") != std::string::npos,
              "the log: the atlas read the game's own eye images directly, through OpenComposite's CopyResource");
        // View 0's cell in the atlas against a texture's bytes (the eye's W x H).
        const auto eye0_differ = [&](ID3D11Texture2D* atlasTex, ID3D11Texture2D* ref, size_t& nonBlack) {
            UINT w0 = 0, h0 = 0, rw = 0, rh = 0;
            const std::vector<uint8_t> px = gpu.read(atlasTex, 4, w0, h0), r = gpu.read(ref, 4, rw, rh);
            size_t differ = px.empty() || r.empty() ? SIZE_MAX : 0;
            nonBlack = 0;
            for (UINT y = 0; y < H && differ != SIZE_MAX; ++y)
                for (UINT x = 0; x < W * 4; ++x) {
                    const uint8_t a8 = px[static_cast<size_t>(y) * w0 * 4 + x];
                    differ += a8 != r[static_cast<size_t>(y) * rw * 4 + x];
                    nonBlack += (x % 4) != 3 && a8 != 0;
                }
            return differ;
        };
        // variant: 0 the shipped read (direct), 1 ac_w2_eye_source=1 (the old read: the control), 2 =2 (the held copy),
        // 3 the shipped read with the finals cleared after OpenComposite's copy (held from the next frame).
        const auto varjo_run = [&](int variant, size_t& differ, size_t& nonBlack, std::string& lines) {
            if (variant == 1 || variant == 2)
                WritePrivateProfileStringW(L"mod_ac", L"ac_w2_eye_source", variant == 1 ? L"1" : L"2", ini.c_str());
            const size_t at = log_text().size();
            a->d3d11_session(device.Get());
            a->views_offered(W, H);
            Game gv;
            gv.g = &gpu;
            gv.W = W;
            gv.H = H;
            gv.varjo = true;
            gv.rewrite = variant == 3;
            check(gv.make(), "the eyes' source: a fresh game");
            composed = 0;
            run(gv, 30);
            differ = SIZE_MAX;
            nonBlack = 0;
            if (composed >= 25 && atlas && gv.submitted[0])
                differ = eye0_differ(atlas, gv.submitted[0].Get(), nonBlack);
            a->session_destroyed();
            WritePrivateProfileStringW(L"mod_ac", L"ac_w2_eye_source", nullptr, ini.c_str());
            lines = log_text().substr(at);
        };
        size_t differ = 0, nonBlack = 0;
        std::string lines;
        varjo_run(0, differ, nonBlack, lines);
        const bool directOk =
            differ == 0 && nonBlack > 0 &&
            lines.find("the game's own eye images (not the released swapchain images): direct") != std::string::npos &&
            lines.find("W2: the atlas copied from the swapchain images") == std::string::npos;
        std::snprintf(what, sizeof(what),
                      "ac_w2 gate varjo-black: source=direct eye0_bytes_differ=%zu eye0_nonblack=%zu -> %s", differ,
                      nonBlack, directOk ? "PASS" : "CHECK (the atlas's eye isn't what the game submitted)");
        std::printf("%s\n", what);
        check(directOk, what);
        varjo_run(1, differ, nonBlack, lines);
        const bool controlBlack = nonBlack == 0 && lines.find(
                                                       "W2: the atlas copied from the swapchain images "
                                                       "(ac_w2_eye_source 1") != std::string::npos;
        std::snprintf(what, sizeof(what), "ac_w2 gate varjo-black control: ac_w2_eye_source=1 eye0_nonblack=%zu -> %s",
                      nonBlack,
                      controlBlack ? "FAIL as it must (the released images read back black)"
                                   : "PASS (wrong: the control should be black)");
        std::printf("%s\n", what);
        check(controlBlack, what);
        varjo_run(2, differ, nonBlack, lines);
        const bool heldOk =
            differ == 0 && nonBlack > 0 &&
            lines.find("not the released swapchain images): held copy (ac_w2_eye_source 2") != std::string::npos;
        std::snprintf(what, sizeof(what), "ac_w2 gate varjo-black held: eye0_bytes_differ=%zu eye0_nonblack=%zu -> %s",
                      differ, nonBlack, heldOk ? "PASS" : "CHECK (the held copy isn't what the game submitted)");
        std::printf("%s\n", what);
        check(heldOk, what);
        varjo_run(3, differ, nonBlack, lines);
        const bool rewriteOk = differ == 0 && nonBlack > 0 &&
                               lines.find("image was written after OpenComposite copied it") != std::string::npos &&
                               lines.find("held copy (the game's eye image was written after") != std::string::npos;
        std::snprintf(what, sizeof(what),
                      "ac_w2 gate varjo-black rewrite: the finals cleared after the copy, eye0_bytes_differ=%zu "
                      "eye0_nonblack=%zu -> %s",
                      differ, nonBlack, rewriteOk ? "PASS" : "CHECK (the atlas read the rewritten final)");
        std::printf("%s\n", what);
        check(rewriteOk, what);
    }
    // ac_w2_residual=0: the curve alone: the vignette's slope over the focus box isn't carried: a larger error.
    {
        WritePrivateProfileStringW(L"mod_ac", L"ac_w2_residual", L"0", ini.c_str());
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        Game g2;
        g2.g = &gpu;
        g2.W = W;
        g2.H = H;
        check(g2.make(), "ac_w2_residual=0: a fresh game");
        composed = 0;
        run(g2, 30);
        check(composed >= 25, "ac_w2_residual=0: composed");
        UINT w0 = 0, h0 = 0;
        const std::vector<uint8_t> px = gpu.read(atlas, 4, w0, h0);
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_w2_residual", nullptr, ini.c_str());
        double mean0 = 1, p990 = 1;
        if (px.size() == static_cast<size_t>(w0) * h0 * 4 && w0 == 2 * W)
            transfer_error(px, w0, mean0, p990);
        std::snprintf(what, sizeof(what), "ac_w2_residual=0: the curve alone, the vignette's slope not carried: mean %.2f "
                                          "8-bit steps (with the residual %.2f)",
                      mean0 * 255, mean * 255);
        check(mean0 > 1.5 * mean && mean0 * 255 > 2, what);
    }
    // ac_w2_fit=0: the mean fit (0.9.3's shaders): on this glow-free post the same transfer as the low-quantile fit's.
    {
        WritePrivateProfileStringW(L"mod_ac", L"ac_w2_fit", L"0", ini.c_str());
        const size_t logFit0 = log_text().size();
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        Game g3;
        g3.g = &gpu;
        g3.W = W;
        g3.H = H;
        check(g3.make(), "ac_w2_fit=0: a fresh game");
        composed = 0;
        run(g3, 150);  // (long enough for the transfer to be timed)
        check(composed >= 140, "ac_w2_fit=0: composed");
        UINT w0 = 0, h0 = 0;
        const std::vector<uint8_t> px = gpu.read(atlas, 4, w0, h0);
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_w2_fit", nullptr, ini.c_str());
        double meanM = 1, p99M = 1;
        if (px.size() == static_cast<size_t>(w0) * h0 * 4 && w0 == 2 * W)
            transfer_error(px, w0, meanM, p99M);
        std::snprintf(what, sizeof(what),
                      "ac_w2_fit=0 (the mean fit): mean %.2f, 99th percentile %.2f 8-bit steps (the low-quantile "
                      "fit's %.2f, %.2f)",
                      meanM * 255, p99M * 255, mean * 255, p99 * 255);
        check(meanM * 255 < 2.5 && p99M * 255 < 10 && std::fabs(meanM - mean) * 255 < 1, what);
        // The transfer's GPU time a frame (stamps 8-9 round the atlas's work: the fit, the curve, the residual, the
        // apply), each fit's session (WARP: a CPU rasteriser, so only the ratio means anything).
        const auto transfer_ms = [](const std::string& l) {
            const size_t at = l.rfind(", the transfer ");
            return at == std::string::npos ? std::string("(none)") : l.substr(at + 2, l.find(';', at) - at - 2);
        };
        const std::string all = log_text();
        for (size_t at = all.find("W2: the focus view ", logStart); at != std::string::npos;
             at = all.find("W2: the focus view ", at + 1))
            std::printf("the transfer's GPU time (ac_w2_fit %d): %s\n", at >= logFit0 ? 0 : 1,
                        transfer_ms(all.substr(at, all.find('\n', at) - at)).c_str());
    }
    // issue 126 on the GPU: a strong green glow over a disc in the focus box's left half. The focus picture's right
    // part, away from it, against the glow-free reference, each pixel's green over its red and blue (8-bit steps, its
    // size averaged: the residual cancels a cell's mean, not the tint of the pixels whose bins the glow lifted): the
    // mean fit (ac_w2_fit 0) tints them, the low-quantile fit (the default) stays at the glow-free picture's.
    const auto right_tint = [&](const std::vector<uint8_t>& px, UINT stride) {
        double s = 0;
        size_t n = 0;
        for (UINT y = 0; y < FH; ++y)
            for (UINT x = FW * 13 / 20; x < FW; ++x, ++n) {
                double er[3];
                for (int ch = 0; ch < 3; ++ch)
                    er[ch] = px[(static_cast<size_t>(H + y) * stride + x) * 4 + ch] - 255.0 * expected(x, y, ch);
                s += std::fabs(er[1] - (er[0] + er[2]) / 2);
            }
        return n ? s / static_cast<double>(n) : 99.0;
    };
    const double clean =
        atlasPx.size() == static_cast<size_t>(aw) * ah * 4 && aw == 2 * W ? right_tint(atlasPx, aw) : 99;
    double tint[2] = {99, 99};
    for (int fit = 0; fit < 2; ++fit) {
        if (fit == 0)
            WritePrivateProfileStringW(L"mod_ac", L"ac_w2_fit", L"0", ini.c_str());
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        Game gg;
        gg.g = &gpu;
        gg.W = W;
        gg.H = H;
        gg.glow = true;
        check(gg.make(), "the glow: a fresh game");
        composed = 0;
        run(gg, 30);
        UINT w0 = 0, h0 = 0;
        const std::vector<uint8_t> px = gpu.read(atlas, 4, w0, h0);
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_w2_fit", nullptr, ini.c_str());
        if (composed >= 25 && px.size() == static_cast<size_t>(w0) * h0 * 4 && w0 == 2 * W)
            tint[fit] = right_tint(px, w0);
    }
    std::snprintf(what, sizeof(what),
                  "a green glow over the box's left half: its right part's pixels tinted by %.2f 8-bit steps with "
                  "the mean fit, %.2f with the low-quantile fit (%.2f without the glow)",
                  tint[0], tint[1], clean);
    check(tint[0] > tint[1] + 0.5 && tint[1] < clean + 0.3, what);

    const std::string log = log_text().substr(logStart, logMain - logStart);
    const auto has = [&](const char* s) { return log.find(s) != std::string::npos; };
    check(has("ac: W2: ac_w2 1, ac_w2_follow 0, ac_w2_residual 100, ac_w2_ab 1 (the box 0.350 x 0.350 of each eye's "
              "tangents) (W1's doubling on with it") &&
              has("W2 on (ac_w2 1, session ") && has("viewport 408,0 280x224 (the focus view 280x224") &&
              has(", ac_w2_fit 1") && has("the curve each bin's 25th percentile (ac_w2_fit 1: glow-robust)") &&
              log_text().find("the curve each bin's mean (ac_w2_fit 0)", logMain) != std::string::npos,
          "W2 on: its settings, the focus viewport beside the eye past the gap, the fit (ac_w2_fit 0 in its own run)");
    check(has(", ac_w2_fit 1, ac_w2_monotone 1") && has("each channel's curve made non-decreasing (ac_w2_monotone 1: a "
                                                        "brighter colour never comes out darker)"),
          "ac_w2_monotone unset: 1, said in the settings line and W2's");
    check(has("W2 geometry (session ") && has("(2.000x the eye's density across, 2.000x down)"),
          "the geometry line: the focus view at twice the eye's density");
    check(has("W2 projection check (eye 0 = view 1): ") && has("-> MATCH (the record's eye edges are the frustum the game "
                                                               "drew)"),
          "the projection check: cbCamera's projection is the recorded eye edges");
    check(has("the eye order seen in OpenComposite's copies of the eyes' finals: view 0 (left) is the game's eye 1 (drawn "
              "second), view 1 its eye 0 (it was assumed the other way: this frame refused, the next drawn with it)") &&
              has("not composed: the eye order learned this frame differs from the one the frame was drawn with"),
          "the eye order learned from the copies (right eye first), the first frame refused");
    check(has("W2: the core composes from an atlas of W2's 800x640 (format 27)") &&
              has("the first four views handed to the core's compositor"),
          "the atlas: the eye images' typeless family");
    check(has("W2 compare result (view 0, the focus picture vs the eye's final): ") &&
              has("W2 compare result (view 1, the focus picture vs the eye's final): ") &&
              has("-> PASS (the focus picture looks like the eye's final there)") &&
              !has("-> FAIL (the focus picture's look is off the eye's final)"),
          "the focus picture against the eye's final over the focus rectangle: PASS, both views");
    check(has("W2 compare result (eye 0, the room vs the eye's scene colour): ") &&
              has("-> PASS (the focus camera shows the eye's scene there)") &&
              !has("-> FAIL (the focus camera isn't showing the eye's scene there)"),
          "the room against the eye's scene colour before any post: PASS");
    check(has("W2 census (the session so far, ") && has("draws a frame: the doubled scene parts 6.0"),
          "the census: the scene parts' draws, and what's outside them");
    check(has("ac_save (scene frame 20): view 0's eye final queued, its focus picture queued, and the focus picture (left) "
              "beside the eye's final over the focus rectangle ") &&
              has("save ac-W2-focus-final-and-eye-crop-upscaled-view0-scene-frame20: written ") &&
              has("save ac-W2-focus-final-view0-scene-frame20: written ") &&
              has("save ac-W2-eye-final-view0-scene-frame20: written "),
          "ac_save: the eye final, the focus picture and the side-by-side");
    check(has("ac mvr: W2: the focus view 280x224 in the room (2.00x the eye's density), ") && has(" A/B frames with ") &&
              has("eye order seen, doubled 100.0% of scene draws") &&
              has("-> PASS (the focus view composed; its look a colour transfer of the eye's post)"),
          "the verdict after 600 scene frames: PASS");
    check(!has("an exception in"), "no exception in any observer");
    DeleteFileW(ini.c_str());
    return test_result();
}
