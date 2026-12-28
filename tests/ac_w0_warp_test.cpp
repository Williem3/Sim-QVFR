// Assetto Corsa's mod (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks, stage
// W0: a synthetic frame of the game's shape (per eye: the scene into eye-size multisampled colour, a second multisampled
// target and depth; a side pass copying the multisampled depth into an eye-size R32F the way the game's PS_361 does
// (GetDimensions x TEXCOORD, Load: the mid-scene copy the soft particles read); the scene again; the post: a resolve, a
// second depth copy (the post's, as CSP's), then the final 8-bit target lit by both copies). Checked: the layer offers
// the periphery's size (qvfr_focus_own_targets, no atlas); the rule armed at views_offered widens the eye-size
// multisampled textures (the depth copies and the post's targets not); the eyes' viewports stay the game's; the depth
// copies drawn with their MS-dims twin; the eye's final identical to the same frames with ac_widen=0 (a plain
// lower-resolution run); both self-checks PASS and the negative control FAILS; the verdict line after 600 scene frames
// PASS; ac_save at the described frame; the probe's described frame marked with the tracker's passes.
// ac_w0_adopt_warp_test (the device made before the layer loads, adopted at its first call): the side pass's shader is
// one the game made BEFORE the layer loaded (never seen, no twin: Assetto Corsa's start-up PS_361); W0 binds an
// asked-size copy of the widened depth for its draw (the game's view back after it), the final is still the plain run's;
// with ac_unseen_copy=0 the mid-scene check FAILS (it tests the right copy) and its grid says the copy is the eye's
// depth squeezed.
// ac_w0_csp_warp_test (SQVFR_AC_W0_CSP=1): the mid-scene copy is Custom Shaders Patch's region reader (its PS_14264:
// TEXCOORD * gSize, Load; no resinfo, so no MS-dims mark), gSize fed from a pointer to d3d11's GetDesc the "game" took
// from a texture's vtable and calls directly (past the widened texture's own vtable): the core's function-level GetDesc
// answers the asked size, the constants read show it, no fix needed, PASS, the final byte-identical.
// ac_w0_csp_real_warp_test (SQVFR_AC_W0_CSP=2): the same reader fed the REAL width (as the headset showed): measured
// squeezed (a stretch candidate, 0.3.6), the stretched copy bound and measured 1:1, PASS, the negative control FAILS,
// the final byte-identical; with ac_stretch_measure=0 0.3.5's trigger (the real width in its constants) still does it.
// ac_w0_vs_texel_warp_test (SQVFR_AC_W0_CSP=3): the mid-scene copy by a mechanism no constant shows (the headset's
// 2026-12-08 case): its VERTEX shader asks the widened depth its size (resinfo in the VS) and hands texel coordinates
// down, its pixel shader loads (ftoi, ld2dms) and averages the four samples. The first frames' picture is uniform (low
// contrast: undecided, tried again), then measured squeezed, the stretch on, measured 1:1 (verified), the final
// byte-identical; the tone-weighted resolve (reads by SV_Position) judged 1:1 and left alone; the candidates' lines name
// their shaders' hashes and facts (resinfo on MS in the VS), the constants dump's lines are whole; ac_dump_shaders=1 has
// the core write the shaders' bytecode (identical to the creation bytes). A second session (re-learned) with a reader
// that clamps its texel to the asked width: squeezed, not corrected by the stretch: reverted, CHECK.
// ac_w0_sample_scale_warp_test (SQVFR_AC_W0_CSP=4, 0.3.7): the mid-scene copy as the headset's dumps showed Assetto
// Corsa's side passes (PS 6acbc1cc / 14376b0f): the multisampled depth's view bound where the pixel shader declares a
// plain Texture2D, sampled at TEXCOORD (read as a texture of the REAL width: squeezed). Measured squeezed, drawn by its
// sample-scale twin (the core's SQVFR_MVS_SAMPLE_SCALE_TWINS: the UV scaled to the eye's part, no copy), measured 1:1
// (verified), the final byte-identical, PASS; a post pass that leaves the widened depth bound at a register its shader
// doesn't declare (PS 1e3ccbec's shape) is NOT READ, never measured. Then ac_sample_scale_fail=1 (the twin bound with
// scale 1): squeezed with the twin, the stretch takes over and is verified; and ac_sample_scale=0: 0.3.6's stretch alone.
// Every variant: the post's tone-weighted resolve (a candidate reading the widened colour by SV_Position) judged 1:1.
// ac_w1_warp_test (SQVFR_AC_W1=1, mod 0.4.0): the default variant with ac_w1=1 (stage W1: every scene draw also draws a
// second view into the room, the eye's own camera; on WARP by instancing) and a scene draw whose pixel shader reads
// SV_Position: every W0 check above still holds (the eye's final byte-identical to the plain run's), the scene draws
// doubled (100%), the room drawn by the pixel-position twin; the room resolved and read back is the eye's left part,
// byte for byte (colour and the second target); the W1 compares (colour, depth, both eyes) PASS and so does its verdict;
// then ac_w1_pixel_twins=0 (the game's own pixel shaders in the room): the colour compare FAILS (the check can tell),
// the depth's PASSes, the verdict says CHECK.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "engine/texture_widen_record.h"
#include "games/ac/game.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/mod_multi_view.hpp"
#include "mod_api/plugin_adapter.h"
#include "quad/views4_layout.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

#ifndef SQVFR_AC_W0_CSP
#define SQVFR_AC_W0_CSP 0
#endif
#ifndef SQVFR_AC_W0_ADOPT
#define SQVFR_AC_W0_ADOPT 0
#endif
#ifndef SQVFR_AC_W1
#define SQVFR_AC_W1 0
#endif

namespace {

using GetDescFn = void(STDMETHODCALLTYPE*)(ID3D11Texture2D*, D3D11_TEXTURE2D_DESC*);

constexpr char kShaders[] = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    float2 uv = float2((id << 1) & 2, id & 2);
    V v;
    // The scene's depth varies over the eye (so a copy read at the wrong scale shows).
    v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.1 + 0.4 * uv.x + 0.2 * uv.y, 1);
    v.uv = uv;
    return v;
}
struct SceneOut { float4 colour : SV_Target0; float4 mask : SV_Target1; };
SceneOut Scene(V v) {
    float2 q = v.uv * 8.0;
    float s = 0.5 + 0.25 * sin(q.x * 1.3) * cos(q.y * 1.1);
    SceneOut o;
    o.colour = float4(s, s * 0.8, s * 0.6, 1);
    o.mask = float4(v.uv.x, 0, 0, 1);
    return o;
}
Texture2DMS<float> depth : register(t1);
// The game's depth copy (its PS_361): the multisampled depth's size times TEXCOORD, then Load.
float DepthCopy(V v) : SV_Target {
    uint w, h, s;
    depth.GetDimensions(w, h, s);
    return depth.Load(int2(float2(w, h) * v.uv), 0);
}
// Custom Shaders Patch's region reader (its PS_14264, the depth's sample 0 here): the size from its constants.
cbuffer cbData : register(b10) { float4 gRegion; float2 gSize; };
float CspCopy(V v) : SV_Target { return depth.Load(int2((v.uv * gRegion.zw + gRegion.xy) * gSize), 0); }
Texture2DMS<float4> scene : register(t0);
// The post's resolve, tone-weighted (each sample by 1 / (1 + its luminance)), read by SV_Position.
float4 Resolve(V v) : SV_Target {
    int2 p = int2(v.pos.xy);
    float4 c = 0;
    float wsum = 0;
    for (int s = 0; s < 4; ++s) {
        float4 x = scene.Load(p, s);
        float w = 1 / (1 + dot(x.rgb, float3(0.2126, 0.7152, 0.0722)));
        c += x * w;
        wsum += w;
    }
    return c / wsum;
}
// The headset's unknown mechanism: the VERTEX shader asks the widened depth its size and hands texel coordinates down;
// the pixel shader loads them (ftoi, ld2dms) and averages the samples.
Texture2DMS<float> vdepth : register(t1);
struct VT { float4 pos : SV_Position; float2 texel : TEXCOORD0; };
VT VsTexel(uint id : SV_VertexID) {
    float2 uv = float2((id << 1) & 2, id & 2);
    uint w, h, n;
    vdepth.GetDimensions(w, h, n);
    VT v;
    v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    v.texel = uv * float2(w, h);
    return v;
}
float TexelCopy(VT v) : SV_Target {
    int2 p = int2(v.texel);
    float d = 0;
    for (int s = 0; s < 4; ++s) d += depth.Load(p, s);
    return d * 0.25;
}
// The same with its texel clamped to the asked width (gClamp.x: the asked width - 1): squeezed, and not corrected by a
// stretch (past the clamp it reads one texel).
cbuffer cbClamp : register(b10) { float4 gClamp; };
float ClampCopy(VT v) : SV_Target {
    int2 p = int2(v.texel);
    p.x = min(p.x, int(gClamp.x));
    float d = 0;
    for (int s = 0; s < 4; ++s) d += depth.Load(p, s);
    return d * 0.25;
}
// Assetto Corsa's side pass (its PS 6acbc1cc): the multisampled depth's view through a Texture2D declaration, sampled at
// TEXCOORD with a linear sampler.
Texture2D<float> sdepth : register(t1);
SamplerState lin : register(s5);
float SampleCopy(V v) : SV_Target { return sdepth.SampleLevel(lin, v.uv, 0); }
Texture2D<float> extra6 : register(t6);
Texture2D<float> extra7 : register(t7);
Texture2D<float> extra8 : register(t8);
Texture2D<float> extra9 : register(t9);
float FiveCopies(V v) : SV_Target {
    return (SampleCopy(v) + extra6.SampleLevel(lin, v.uv, 0) + extra7.SampleLevel(lin, v.uv, 0) +
            extra8.SampleLevel(lin, v.uv, 0) + extra9.SampleLevel(lin, v.uv, 0)) * 0.2;
}
// Its post pass that leaves the widened depth bound at t1 and declares t0 alone (its PS 1e3ccbec).
Texture2D<float4> hdr : register(t0);
float4 Gamma(V v) : SV_Target { return pow(saturate(hdr.SampleLevel(lin, v.uv, 0) * 0.8), 1.0 / 2.2); }
// A scene with structure in its depth (SV_Depth, not a plane), uniform while flat.x is 1 (low contrast).
cbuffer cbFlat : register(b1) { float4 flat; };
struct SceneDepthOut { float4 colour : SV_Target0; float4 mask : SV_Target1; float depth : SV_Depth; };
SceneDepthOut SceneDepth(V v) {
    float2 q = v.uv * 8.0;
    float s = flat.x > 0.5 ? 0.5 : 0.5 + 0.25 * sin(q.x * 1.3) * cos(q.y * 1.1);
    SceneDepthOut o;
    o.colour = float4(s, s * 0.8, s * 0.6, 1);
    o.mask = float4(v.uv.x, 0, 0, 1);
    o.depth = flat.x > 0.5 ? 0.5 : 0.3 + 0.15 * sin(v.uv.x * 23.0) * cos(v.uv.y * 7.0) + 0.2 * v.uv.x;
    return o;
}
// W1's scene draw that reads SV_Position (a screen-space effect): nearer than the scene (it passes the depth test), its
// colour a ramp over the screen's pixels (the room's pixels must read the eye's positions: the pixel-position twin).
V VsNear(uint id : SV_VertexID) {
    V v = VS(id);
    v.pos.z *= 0.5;
    return v;
}
SceneOut ScenePos(V v) {
    SceneOut o;
    o.colour = float4(v.pos.x * 0.004, v.pos.y * 0.005, 0.25 + 0.5 * v.uv.x, 1);
    o.mask = float4(frac(v.pos.x / 3.0), v.uv.y, 0, 1);
    return o;
}
Texture2D<float4> resolved : register(t2);
Texture2D<float> copy : register(t3);
Texture2D<float> postCopy : register(t4);
// The final: the scene lit by the depth copies at the pixel (as the soft particles fade by the mid-scene one).
float4 Final(V v) : SV_Target {
    int3 p = int3(v.pos.xy, 0);
    return saturate(resolved.Load(p) * (0.4 + copy.Load(p)) * (0.75 + 0.25 * postCopy.Load(p)));
}
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_w0", nullptr, nullptr, entry, profile, 0, 0, &code, &errors)))
        return {};
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

struct Game {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    UINT W = 0, H = 0;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> scenePs, copyPs, resolvePs, finalPs, cspPs;
    ComPtr<ID3D11VertexShader> nearVs;  // W1: the scene draw that reads SV_Position
    ComPtr<ID3D11PixelShader> posPs;
    ComPtr<ID3D11Buffer> cbData;
    // Variant 3: the side pass's vertex shader (texel coordinates from the depth's size), the clamp's constants, the
    // flat scene's switch and for how many of this game's frames the scene is uniform.
    ComPtr<ID3D11VertexShader> sideVs;
    ComPtr<ID3D11PixelShader> texelPs, clampPs;
    ComPtr<ID3D11Buffer> clampCb, flatCb;
    // Variant 4: the side pass sampling the depth through a Texture2D declaration, the post pass not declaring it, their
    // sampler and the post pass's target.
    ComPtr<ID3D11PixelShader> samplePs, gammaPs;
    ComPtr<ID3D11SamplerState> linear;
    ComPtr<ID3D11Texture2D> bright;
    ComPtr<ID3D11RenderTargetView> brightRtv;
    // Custom Shaders Patch 0.3.2's half-size copy (the windscreen's rain): the same sampling pass, half the eye's size.
    bool half = false;
    enum class Reader { Plain, Instanced, Partial, Five } reader = Reader::Plain;
    ComPtr<ID3D11PixelShader> fivePs;
    ComPtr<ID3D11DeviceContext1> c1;
    ComPtr<ID3D11Buffer> sentinel;
    bool rangeBack = true;
    ComPtr<ID3D11Texture2D> halfCopy;
    ComPtr<ID3D11RenderTargetView> halfRtv;
    bool clamp = false;
    int flatFrames = 0, frames = 0;
    GetDescFn cachedGetDesc = nullptr;  // d3d11's GetDesc as a texture's vtable names it, called directly (CSP-style)
    ID3D11PixelShader* sidePs = nullptr;  // the mid-scene copy's shader: copyPs, or one made before the layer loaded
    ComPtr<ID3D11Buffer> camera;
    ComPtr<ID3D11Texture2D> scene, mask, depth, copy, postCopy, resolve, finalTex[2];
    // CSP's readable copy of the depth: an eye-size multisampled texture bound SHADER_RESOURCE only, refreshed from the
    // depth by CopyResource in each eye (the real depth is bound as the depth target), read by the mid-scene pass.
    ComPtr<ID3D11Texture2D> cspCopy;
    ComPtr<ID3D11ShaderResourceView> cspCopySrv;
    ComPtr<ID3D11RenderTargetView> sceneRtv, maskRtv, copyRtv, postCopyRtv, resolveRtv, finalRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, depthSrv, resolveSrv, copySrv, postCopySrv;
    bool viewBack = true;  // after each side pass's draw the game's depth view is bound where it bound it

    bool target(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t,
                ComPtr<ID3D11RenderTargetView>* rtv) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t)) &&
               (!rtv || SUCCEEDED(d->CreateRenderTargetView(t.Get(), nullptr, rtv->GetAddressOf())));
    }
    bool make() {
        const auto v = compile("VS", "vs_5_0"), s = compile("Scene", "ps_5_0"), cp = compile("DepthCopy", "ps_4_1"),
                   r = compile("Resolve", "ps_5_0"), fi = compile("Final", "ps_5_0");
        if (v.empty() || s.empty() || cp.empty() || r.empty() || fi.empty())
            return false;
        bool ok = SUCCEEDED(d->CreateVertexShader(v.data(), v.size(), nullptr, &vs)) &&
                  SUCCEEDED(d->CreatePixelShader(s.data(), s.size(), nullptr, &scenePs)) &&
                  SUCCEEDED(d->CreatePixelShader(cp.data(), cp.size(), nullptr, &copyPs)) &&
                  SUCCEEDED(d->CreatePixelShader(r.data(), r.size(), nullptr, &resolvePs)) &&
                  SUCCEEDED(d->CreatePixelShader(fi.data(), fi.size(), nullptr, &finalPs));
        D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera));
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ok = ok && target(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene, &sceneRtv) &&
             target(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 4, rs, mask, &maskRtv) &&
             target(W, H, DXGI_FORMAT_R32_FLOAT, 1, rs, copy, &copyRtv) &&
             target(W, H, DXGI_FORMAT_R32_FLOAT, 1, rs, postCopy, &postCopyRtv) &&
             target(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, resolve, &resolveRtv) &&
             target(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0], &finalRtv[0]) &&
             target(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1], &finalRtv[1]) &&
             target(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth, nullptr) &&
             target(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_SHADER_RESOURCE, cspCopy, nullptr);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        D3D11_SHADER_RESOURCE_VIEW_DESC ds = {};
        ds.Format = DXGI_FORMAT_R32_FLOAT;
        ds.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
        ok = ok && SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
             SUCCEEDED(d->CreateShaderResourceView(depth.Get(), &ds, &depthSrv)) &&
             SUCCEEDED(d->CreateShaderResourceView(cspCopy.Get(), &ds, &cspCopySrv)) &&
             SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
             SUCCEEDED(d->CreateShaderResourceView(resolve.Get(), nullptr, &resolveSrv)) &&
             SUCCEEDED(d->CreateShaderResourceView(copy.Get(), nullptr, &copySrv)) &&
             SUCCEEDED(d->CreateShaderResourceView(postCopy.Get(), nullptr, &postCopySrv));
        if (!sidePs)
            sidePs = copyPs.Get();
#if SQVFR_AC_W1
        const auto nv = compile("VsNear", "vs_5_0"), sp = compile("ScenePos", "ps_5_0");
        ok = ok && !nv.empty() && !sp.empty() && SUCCEEDED(d->CreateVertexShader(nv.data(), nv.size(), nullptr, &nearVs)) &&
             SUCCEEDED(d->CreatePixelShader(sp.data(), sp.size(), nullptr, &posPs));
#endif
#if SQVFR_AC_W0_CSP == 3
        const auto vt = compile("VsTexel", "vs_5_0"), tc = compile("TexelCopy", "ps_5_0"),
                   cc = compile("ClampCopy", "ps_5_0"), sdp = compile("SceneDepth", "ps_5_0");
        D3D11_BUFFER_DESC kd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const float clampAt[4] = {static_cast<float>(W) - 1, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init = {clampAt, 0, 0};
        scenePs.Reset();
        ok = ok && !vt.empty() && !tc.empty() && !cc.empty() && !sdp.empty() &&
             SUCCEEDED(d->CreateVertexShader(vt.data(), vt.size(), nullptr, &sideVs)) &&
             SUCCEEDED(d->CreatePixelShader(tc.data(), tc.size(), nullptr, &texelPs)) &&
             SUCCEEDED(d->CreatePixelShader(cc.data(), cc.size(), nullptr, &clampPs)) &&
             SUCCEEDED(d->CreatePixelShader(sdp.data(), sdp.size(), nullptr, &scenePs)) &&
             SUCCEEDED(d->CreateBuffer(&kd, &init, &clampCb)) && SUCCEEDED(d->CreateBuffer(&kd, nullptr, &flatCb));
        if (ok)
            sidePs = clamp ? clampPs.Get() : texelPs.Get();
#elif SQVFR_AC_W0_CSP == 4
        const auto sc = compile("SampleCopy", "ps_5_0"), gm = compile("Gamma", "ps_5_0"),
                   sdp = compile("SceneDepth", "ps_5_0");
        D3D11_BUFFER_DESC kd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SAMPLER_DESC smp = {};
        smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        scenePs.Reset();
        ok = ok && !sc.empty() && !gm.empty() && !sdp.empty() &&
             SUCCEEDED(d->CreatePixelShader(sc.data(), sc.size(), nullptr, &samplePs)) &&
             SUCCEEDED(d->CreatePixelShader(gm.data(), gm.size(), nullptr, &gammaPs)) &&
             SUCCEEDED(d->CreatePixelShader(sdp.data(), sdp.size(), nullptr, &scenePs)) &&
             SUCCEEDED(d->CreateSamplerState(&smp, &linear)) && SUCCEEDED(d->CreateBuffer(&kd, nullptr, &flatCb)) &&
             target(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, bright, &brightRtv) &&
             target(W / 2, H / 2, DXGI_FORMAT_R32_FLOAT, 1, rs, halfCopy, &halfRtv);
        if (ok && half) {
            const D3D11_BUFFER_DESC bd = {1024, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            ok = SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c1))) && c1 &&
                 SUCCEEDED(d->CreateBuffer(&bd, nullptr, &sentinel)) && sentinel;
            if (ok && reader == Reader::Five) {
                const auto five = compile("FiveCopies", "ps_5_0");
                ok = !five.empty() && SUCCEEDED(d->CreatePixelShader(five.data(), five.size(), nullptr, &fivePs));
            }
        }
        if (ok)
            sidePs = samplePs.Get();
#elif SQVFR_AC_W0_CSP
        const auto csp = compile("CspCopy", "ps_5_0");
        D3D11_BUFFER_DESC cd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && !csp.empty() && SUCCEEDED(d->CreatePixelShader(csp.data(), csp.size(), nullptr, &cspPs)) &&
             SUCCEEDED(d->CreateBuffer(&cd, nullptr, &cbData));
        if (ok) {
            sidePs = cspPs.Get();
            cachedGetDesc = reinterpret_cast<GetDescFn>((*reinterpret_cast<void***>(copy.Get()))[10]);  // not widened
        }
#endif
        return ok;
    }
    // CSP's constants for its region reader over CSP's copy of the depth: gSize as the "game" finds it.
    void csp_size() {
        D3D11_TEXTURE2D_DESC td = {};
#if SQVFR_AC_W0_CSP == 1
        cachedGetDesc(cspCopy.Get(), &td);  // d3d11's function, past the texture's own vtable
#else
        simqvfr::widen::real_texture_desc(cspCopy.Get(), td);  // the real (widened) size, as the headset's run showed
#endif
        const float k[8] = {0, 0, 1, 1, static_cast<float>(td.Width), static_cast<float>(td.Height), 0, 0};
        c->UpdateSubresource(cbData.Get(), 0, nullptr, k, 0, 0);
        ID3D11Buffer* b = cbData.Get();
        c->PSSetConstantBuffers(10, 1, &b);
    }
    void viewport() {
        const D3D11_VIEWPORT v = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        c->RSSetViewports(1, &v);
    }
    void draw(ID3D11PixelShader* ps) {
        c->PSSetShader(ps, nullptr, 0);
        c->Draw(3, 0);
    }
    void frame() {
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs.Get(), nullptr, 0);
        if (flatCb) {  // variant 3's scene: uniform for its first flatFrames frames
            const float flat[4] = {frames < flatFrames ? 1.0f : 0.0f, 0, 0, 0};
            c->UpdateSubresource(flatCb.Get(), 0, nullptr, flat, 0, 0);
            ID3D11Buffer* fb = flatCb.Get();
            c->PSSetConstantBuffers(1, 1, &fb);
        }
        ++frames;
        if (linear) {  // variant 4's sampler (the game's samLinearSimple at s5)
            ID3D11SamplerState* s = linear.Get();
            c->PSSetSamplers(5, 1, &s);
        }
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[5] = {};
        for (int eye = 0; eye < 2; ++eye) {
            float cam[80] = {};
            cam[18] = eye == 0 ? 0.25f : -0.25f;
            cam[52] = 0.05f;  // near (+208)
            cam[53] = 5000.f;  // far (+212)
            cam[56] = static_cast<float>(W);  // the screen (+224)
            cam[57] = static_cast<float>(H);
            c->UpdateSubresource(camera.Get(), 0, nullptr, cam, 0, 0);
            ID3D11Buffer* cb[] = {camera.Get()};
            c->VSSetConstantBuffers(0, 1, cb);
            // The game's order: the scene targets bound, the depth cleared (the eye's start), the colours, the draws.
            ID3D11RenderTargetView* mrt[2] = {sceneRtv.Get(), maskRtv.Get()};
            c->OMSetRenderTargets(2, mrt, dsv.Get());
            viewport();
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            c->ClearRenderTargetView(maskRtv.Get(), black);
            draw(scenePs.Get());
            // The side pass: the depth (CSP's readable copy of it, refreshed now by CopyResource once the depth is no
            // longer bound) copied into the eye-size R32F (the game's PS_361).
            ID3D11RenderTargetView* r = copyRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            c->CopyResource(cspCopy.Get(), depth.Get());
            viewport();
            ID3D11ShaderResourceView* csrv[] = {cspCopySrv.Get()};
            c->PSSetShaderResources(1, 1, csrv);
            if (cspPs)
                csp_size();
            if (sideVs) {  // variant 3: the side pass's own vertex shader reads the depth's size
                c->VSSetShader(sideVs.Get(), nullptr, 0);
                c->VSSetShaderResources(1, 1, csrv);
                ID3D11Buffer* k = clampCb.Get();
                c->PSSetConstantBuffers(10, 1, &k);
            }
            draw(sidePs);
            if (sideVs) {
                ID3D11ShaderResourceView* noView = nullptr;
                c->VSSetShaderResources(1, 1, &noView);
                c->VSSetShader(vs.Get(), nullptr, 0);
            }
            ID3D11ShaderResourceView* back = nullptr;
            c->PSGetShaderResources(1, 1, &back);
            viewBack = viewBack && back == cspCopySrv.Get();
            if (back)
                back->Release();
            if (half && halfRtv) {
                r = halfRtv.Get();
                c->OMSetRenderTargets(1, &r, nullptr);
                D3D11_VIEWPORT hv = {0, 0, static_cast<float>(W / 2), static_cast<float>(H / 2), 0, 1};
                if (reader == Reader::Partial) hv.Width -= 1;
                c->RSSetViewports(1, &hv);
                const UINT first = 32, num = 16;
                c1->PSSetConstantBuffers1(9, 1, sentinel.GetAddressOf(), &first, &num);
                if (reader == Reader::Instanced) {
                    c->PSSetShader(samplePs.Get(), nullptr, 0);
                    c->DrawInstanced(3, 1, 0, 0);
                } else if (reader == Reader::Five) {
                    ID3D11ShaderResourceView* extra[] = {csrv[0], csrv[0], csrv[0], csrv[0]};
                    c->PSSetShaderResources(6, 4, extra);
                    draw(fivePs.Get());
                    c->PSSetShaderResources(6, 4, none);
                } else {
                    draw(samplePs.Get());
                }
                ComPtr<ID3D11Buffer> restored;
                UINT offset = 0, length = 0;
                c1->PSGetConstantBuffers1(9, 1, &restored, &offset, &length);
                rangeBack = rangeBack && restored.Get() == sentinel.Get() && offset == first && length == num;
                ID3D11Buffer* empty = nullptr;
                c->PSSetConstantBuffers(9, 1, &empty);
            }
            c->PSSetShaderResources(0, 5, none);
            c->OMSetRenderTargets(2, mrt, dsv.Get());
            viewport();
            draw(scenePs.Get());
            if (posPs) {  // W1: a scene draw whose pixel shader reads SV_Position
                c->VSSetShader(nearVs.Get(), nullptr, 0);
                draw(posPs.Get());
                c->VSSetShader(vs.Get(), nullptr, 0);
            }
            // The post.
            r = resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            ID3D11ShaderResourceView* s[] = {sceneSrv.Get()};
            c->PSSetShaderResources(0, 1, s);
            draw(resolvePs.Get());
            c->PSSetShaderResources(0, 5, none);
            if (gammaPs) {  // variant 4: a post pass reading t0, the widened depth left bound at t1 (not declared)
                r = brightRtv.Get();
                c->OMSetRenderTargets(1, &r, nullptr);
                viewport();
                ID3D11ShaderResourceView* gs[] = {resolveSrv.Get(), depthSrv.Get()};
                c->PSSetShaderResources(0, 2, gs);
                draw(gammaPs.Get());
                c->PSSetShaderResources(0, 5, none);
            }
            // The post's own depth copy (CSP's: a shader seen made, drawn by its twin).
            r = postCopyRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            ID3D11ShaderResourceView* dsrv[] = {depthSrv.Get()};
            c->PSSetShaderResources(1, 1, dsrv);
            draw(copyPs.Get());
            c->PSSetShaderResources(0, 5, none);
            r = finalRtv[eye].Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            ID3D11ShaderResourceView* f[] = {resolveSrv.Get(), copySrv.Get(), postCopySrv.Get()};
            c->PSSetShaderResources(2, 3, f);
            draw(finalPs.Get());
            c->PSSetShaderResources(0, 5, none);
        }
        c->OMSetRenderTargets(2, std::vector<ID3D11RenderTargetView*>{sceneRtv.Get(), maskRtv.Get()}.data(), dsv.Get());
        c->OMSetRenderTargets(0, nullptr, nullptr);
        D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        ComPtr<ID3D11Query> done;
        if (SUCCEEDED(d->CreateQuery(&qd, &done))) {
            c->End(done.Get());
            BOOL finished = FALSE;
            for (int i = 0; i < 2000 && c->GetData(done.Get(), &finished, sizeof(finished), 0) != S_OK; ++i)
                Sleep(1);
        }
    }
    // A single-sampled target's bytes (`bpp` bytes a texel: 4 for RGBA8 / R32F, 8 for RGBA16F).
    std::vector<uint8_t> read(ID3D11Texture2D* t, UINT bpp = 4) {
        D3D11_TEXTURE2D_DESC td = {};
        t->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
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
    // The game's PS_361 pass outside the eyes: `srv` (a multisampled depth view) read into the R32F copy; its bytes.
    std::vector<uint8_t> depth_pass(ID3D11ShaderResourceView* srv) {
        ID3D11RenderTargetView* r = copyRtv.Get();
        c->OMSetRenderTargets(1, &r, nullptr);
        viewport();
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs.Get(), nullptr, 0);
        c->PSSetShaderResources(1, 1, &srv);
        draw(copyPs.Get());
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(1, 1, &none);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        return read(copy.Get());
    }
};

std::string log_text() { return read_text(simqvfr::log_file()); }

bool widened(const SqvfrHost& host, ID3D11Texture2D* t, SqvfrTextureWidened& w) {
    w = {sizeof(SqvfrTextureWidened)};
    return host.texture_widened(t, &w) == 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"simqvfr-ac-w0-warp-test.ini");
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_probe_at", L"20", ini.c_str());  // a frame described, eye 0 saved there
    WritePrivateProfileStringW(L"mod_ac", L"ac_save", L"1", ini.c_str());
    // 0.9.0: the shipped defaults run W2..W5 and no self-checks: this test keeps its stage (W0, or W1 alone) and checks.
    WritePrivateProfileStringW(L"mod_ac", L"ac_checks", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w1_ab", L"1", ini.c_str());
#if SQVFR_AC_W1
    WritePrivateProfileStringW(L"mod_ac", L"ac_w1", L"1", ini.c_str());  // stage W1 on
#endif
#if SQVFR_AC_W0_CSP == 3
    WritePrivateProfileStringW(L"mod_ac", L"ac_dump_shaders", L"1", ini.c_str());  // the shaders' bytecode written
    const std::wstring shadersDir = simqvfr::captures_directory() + L"\\shaders";  // this test's own (its log folder's)
    {
        std::error_code ec;
        std::filesystem::remove_all(shadersDir, ec);  // a run before this one's files: none counted again
    }
#endif
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    const size_t logStart = log_text().size();

#if SQVFR_AC_W0_ADOPT
    // ac_w0_adopt_warp_test: the game's device made BEFORE the layer loads (Assetto Corsa makes its device and swap chain,
    // then starts VR), so no creation of it is ever seen: the service adopts it at the game's first call on it.
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &context)),
          "the game's WARP device, made before the layer loads");
    if (!device)
        return test_result();
    void* const* const plainVtable = *reinterpret_cast<void* const* const*>(device.Get());
    // One of the game's start-up shaders, made before the layer loads: the mid-scene depth copy (its PS_361 pattern).
    // The service never sees it made: no seen mark, no twin.
    ComPtr<ID3D11PixelShader> unseenPs;
    {
        const auto code = compile("DepthCopy", "ps_4_1");
        check(!code.empty() && SUCCEEDED(device->CreatePixelShader(code.data(), code.size(), nullptr, &unseenPs)),
              "the game's mid-scene depth copy shader, made before the layer loads");
    }
#endif
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/')
            ch = L'\\';
    std::string why;
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!a)
        return test_result();
    float uv[4][4] = {};
    ID3D11Texture2D* const eyes[2] = {nullptr, nullptr};
    const XrRect2Di rects[2] = {};
    check(a->has_qvfr() && a->qvfr_separate_views() && a->qvfr_focus_own_targets() && !a->qvfr_composable() &&
              a->qvfr_compose_d3d11() && a->observes_d3d11() && !a->qvfr_live_resolution() &&
              !a->qvfr_views_atlas_rects(eyes, rects, uv),
          "its answers: QVFR on separate views, the focus views its own (the periphery's size offered), no atlas in W0");
    a->instance_created(ini.c_str(), L"views4");
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.ini = ini.c_str();
    check(a->qvfr_start(start), "QVFR started (W0)");
    check(a->qvfr_offer_scale(start.layout) == 1.0, "the offer: the periphery's size, no room in the image");
    const UINT W = 200, H = 160;  // the periphery at 50% of a 400x320 eye: the focus view 140 wide, room 160
    a->views_offered(W, H);
    const SqvfrHost& host = simqvfr::mod_api::host_table();

#if SQVFR_AC_W0_ADOPT
    // OpenComposite's start: a short session on its own temporary device (hooked at its creation); the game loads the
    // track on its own device meanwhile (its shaders and eye targets: the first call adopts it); then the session that
    // runs, on the game's device.
    {
        ComPtr<ID3D11Device> temporary;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &temporary, nullptr,
                          nullptr);
        check(temporary != nullptr, "OpenComposite's temporary device (hooked at its creation)");
        a->d3d11_session(temporary.Get());
        a->session_destroyed();
    }
    a->views_offered(W, H);
    check(*reinterpret_cast<void* const* const*>(device.Get()) == plainVtable,
          "the game's device not seen yet (d3d11's own vtable)");
    Game g;
    g.d = device.Get();
    g.c = context.Get();
    g.W = W;
    g.H = H;
    g.sidePs = unseenPs.Get();
    check(g.make(), "the game's shaders and targets, made on its device before its session (adopted at the first call)");
    check(*reinterpret_cast<void* const* const*>(device.Get()) != plainVtable, "the game's device adopted (on a copy)");
    a->d3d11_session(device.Get());
    check(host.d3d11_hooks_installed() == 1, "the session's hooks in");
    check(host.multi_view_shaders_count(SQVFR_MVS_COUNT_SESSION_DEVICE) == SQVFR_MVS_DEVICE_ADOPTED,
          "the session's device: adopted");
#else
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &context)),
          "a WARP device (hooked from its creation by the multi-view service)");
    if (!device)
        return test_result();
    // OpenComposite's start: a short session, then the one that runs.
    a->d3d11_session(device.Get());
    a->session_destroyed();
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    check(host.d3d11_hooks_installed() == 1, "the session's hooks in");

    Game g;
    g.d = device.Get();
    g.c = context.Get();
    g.W = W;
    g.H = H;
    check(g.make(), "the game's shaders and targets (made after the rule was armed)");
#endif
#if SQVFR_AC_W0_CSP == 3
    g.flatFrames = 45;  // a uniform picture first: the candidates' first measures can't tell (low contrast)
#endif
    SqvfrTextureWidened ws = {}, wm = {}, wd = {}, wc = {};
    check(widened(host, g.scene.Get(), ws) && ws.askedWidth == W && ws.width == W + 160 && ws.height == H &&
              widened(host, g.mask.Get(), wm) && widened(host, g.depth.Get(), wd) && wd.width == W + 160,
          "widened: the scene colour, its second multisampled target and the depth (asked 200x160, made 360x160)");
    SqvfrTextureWidened wcsp = {};
    check(widened(host, g.cspCopy.Get(), wcsp) && wcsp.width == W + 160,
          "widened too: CSP's read-only copy of the depth (bind SHADER_RESOURCE only, ac_widen_any_bind's default)");
    check(!widened(host, g.copy.Get(), wc) && !widened(host, g.resolve.Get(), wc) && !widened(host, g.finalTex[0].Get(), wc),
          "as asked: the depth copy, the resolve and the finals (not multisampled)");
    D3D11_TEXTURE2D_DESC sd = {};
    g.scene->GetDesc(&sd);
    check(sd.Width == W, "the game asks the scene target its size: the size it asked for");
    IUnknown* twin = nullptr;
    UINT ts = sizeof(twin);
    check(SUCCEEDED(g.copyPs->GetPrivateData(sqvfr::kMultiViewMsDimsTwin, &ts, &twin)) && twin,
          "the depth copy's shader carries its MS-dims twin");
    if (twin)
        twin->Release();
    UINT seen = 0, seenSize = sizeof(seen);
    check(SUCCEEDED(g.copyPs->GetPrivateData(sqvfr::kMultiViewShaderSeen, &seenSize, &seen)) && seen == 1,
          "the shaders made since the service saw the device carry the seen mark");
#if SQVFR_AC_W0_ADOPT
    seenSize = sizeof(seen);
    twin = nullptr;
    ts = sizeof(twin);
    check(FAILED(unseenPs->GetPrivateData(sqvfr::kMultiViewShaderSeen, &seenSize, &seen)) &&
              FAILED(unseenPs->GetPrivateData(sqvfr::kMultiViewMsDimsTwin, &ts, &twin)),
          "the shader made before the layer loaded: no seen mark, no twin");
#endif

    for (int f = 0; f < 610; ++f) {
        g.frame();
        a->frame_end();
    }
    for (int f = 0; f < 4; ++f) {  // the last reads back
        g.frame();
        a->frame_end();
    }
    const std::vector<uint8_t> wide = g.read(g.finalTex[0].Get());
    a->session_destroyed();
    check(g.viewBack, "after each side pass's draw the game's own depth view is bound where it bound it");
#if SQVFR_AC_W1
    const size_t afterMain = log_text().size();
    // The room read back (the hooks out): each widened multisampled target resolved at its real size, the room's columns
    // (x 200..359) against the eye's own (x 0..159), byte for byte.
    {
        const auto room_vs_eye = [&](ID3D11Texture2D* t, DXGI_FORMAT f, UINT bpp, size_t& differ, size_t& nonzero) {
            D3D11_TEXTURE2D_DESC rd = {};
            simqvfr::widen::real_texture_desc(t, rd);
            rd.SampleDesc.Count = 1;
            rd.SampleDesc.Quality = 0;
            rd.Format = f;
            rd.Usage = D3D11_USAGE_DEFAULT;
            rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            rd.CPUAccessFlags = rd.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> flat;
            if (rd.Width != W + 160 || FAILED(device->CreateTexture2D(&rd, nullptr, &flat)))
                return false;
            context->ResolveSubresource(flat.Get(), 0, t, 0, f);
            const std::vector<uint8_t> px = g.read(flat.Get(), bpp);
            if (px.size() != static_cast<size_t>(rd.Width) * rd.Height * bpp)
                return false;
            differ = nonzero = 0;
            for (UINT y = 0; y < rd.Height; ++y)
                for (UINT x = 0; x < 160; ++x)
                    for (UINT b = 0; b < bpp; ++b) {
                        const uint8_t eye = px[(static_cast<size_t>(y) * rd.Width + x) * bpp + b];
                        const uint8_t room = px[(static_cast<size_t>(y) * rd.Width + W + x) * bpp + b];
                        differ += eye != room;
                        nonzero += room != 0;
                    }
            return true;
        };
        size_t cd = 0, cn = 0, md = 0, mn = 0;
        const bool cr = room_vs_eye(g.scene.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 8, cd, cn),
                   mr = room_vs_eye(g.mask.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 4, md, mn);
        char roomWhat[320];
        std::snprintf(roomWhat, sizeof(roomWhat), "W1: the room is the eye's left part byte for byte (colour: %zu bytes "
                                                  "differ, %zu non-zero; second target: %zu differ, %zu non-zero)",
                      cd, cn, md, mn);
        check(cr && mr && cd == 0 && md == 0 && cn > 160 * H && mn > 160 * H, roomWhat);
    }
#endif

    // The same frames with ac_widen=0: every target as asked, the game's own shaders throughout.
    WritePrivateProfileStringW(L"mod_ac", L"ac_widen", L"0", ini.c_str());
    a->d3d11_session(device.Get());  // (each session reads the settings)
    a->views_offered(W, H);          // the rule cleared
    Game plain;
    plain.d = device.Get();
    plain.c = context.Get();
    plain.W = W;
    plain.H = H;
    check(plain.make() && !widened(host, plain.scene.Get(), wc) && !widened(host, plain.depth.Get(), wc),
          "ac_widen=0: the targets made as asked");
    for (int f = 0; f < 8; ++f) {
        plain.frame();
        a->frame_end();
    }
    const std::vector<uint8_t> stock = plain.read(plain.finalTex[0].Get());
    a->session_destroyed();
    // The control: widened targets drawn with no session observing (no swap): the game's depth copy reads the widened
    // size, and its final is not the plain run's.
    WritePrivateProfileStringW(L"mod_ac", L"ac_widen", L"1", ini.c_str());
    a->d3d11_session(device.Get());
    a->views_offered(W, H);  // the rule armed again
    a->session_destroyed();  // and nothing observing
    Game control;
    control.d = device.Get();
    control.c = context.Get();
    control.W = W;
    control.H = H;
    check(control.make() && widened(host, control.depth.Get(), wc), "the control: widened targets, nothing observing");
    for (int f = 0; f < 4; ++f) {
        control.frame();
        a->frame_end();
    }
    const std::vector<uint8_t> squashed = control.read(control.finalTex[0].Get());
    size_t controlDiffer = 0;
    for (size_t i = 0; i < squashed.size() && i < stock.size(); ++i)
        controlDiffer += squashed[i] != stock[i];
    char control_what[256];
    std::snprintf(control_what, sizeof(control_what), "the control: without the twin the game's depth copy is squashed and "
                                                      "%zu of %zu bytes of its final differ from the plain run's",
                  controlDiffer, squashed.size());
    check(controlDiffer > squashed.size() / 4, control_what);
#if SQVFR_AC_W0_CSP == 4
    // The same reader into a half-size target (Custom Shaders Patch 0.3.2's previous frame, the windscreen's rain): no
    // candidate, its twin bound all the same: the plain run's picture; with ac_sample_scale=0, squeezed (the control).
    {
        std::vector<uint8_t> halves[3];
        // Plain, widened, scaling disabled, one instance, partial viewport, five widened sources.
        for (int pass = 0; pass < 6; ++pass) {
            const size_t before = log_text().size();
            WritePrivateProfileStringW(L"mod_ac", L"ac_widen", pass == 0 ? L"0" : L"1", ini.c_str());
            WritePrivateProfileStringW(L"mod_ac", L"ac_sample_scale", pass == 2 ? L"0" : nullptr, ini.c_str());
            a->d3d11_session(device.Get());
            a->views_offered(W, H);
            Game v;
            v.d = device.Get();
            v.c = context.Get();
            v.W = W;
            v.H = H;
            v.half = true;
            if (pass == 3) v.reader = Game::Reader::Instanced;
            if (pass == 4) v.reader = Game::Reader::Partial;
            if (pass == 5) v.reader = Game::Reader::Five;
            const bool ready = v.make() && widened(host, v.cspCopy.Get(), wc) == (pass != 0);
            check(ready, "the half-size reader's game: Context1, sentinel and targets");
            if (ready && pass >= 3) {
                auto* reader = pass == 5 ? v.fivePs.Get() : v.samplePs.Get();
                IUnknown* scale = nullptr;
                UINT bytes = sizeof(scale);
                check(SUCCEEDED(reader->GetPrivateData(sqvfr::kMultiViewSampleScaleTwin, &bytes, &scale)) && scale,
                      "the excluded reader has a scale twin available");
                if (scale) scale->Release();
            }
            for (int f = 0; ready && f < 8; ++f) {
                v.frame();
                a->frame_end();
            }
            if (ready && pass < 3) halves[pass] = v.read(v.halfCopy.Get());
            check(ready && v.rangeBack, "the half-size reader restores the game's b9 buffer, offset and length");
            a->session_destroyed();
            const auto whole = log_text();
            check(whole.size() > before, "the half-size reader produced a fresh session log");
            const std::string l = whole.size() > before ? whole.substr(before) : std::string();
            const bool said = l.find("another reader of a widened texture: PS ") != std::string::npos;
            check(said == (pass == 1), "the half-size reader: said when its twin draws it, only then");
        }
        WritePrivateProfileStringW(L"mod_ac", L"ac_sample_scale", nullptr, ini.c_str());
        const auto depths = [&](const std::vector<uint8_t>& px) {
            const size_t pixels = static_cast<size_t>(W / 2) * (H / 2);
            if (px.size() != pixels * sizeof(float)) return std::vector<float>{};
            std::vector<float> v(pixels);
            std::memcpy(v.data(), px.data(), px.size());
            if (!std::all_of(v.begin(), v.end(), [](float value) { return std::isfinite(value); }))
                return std::vector<float>{};
            return v;
        };
        const std::vector<float> plainHalf = depths(halves[0]);
        size_t off[3] = {};  // texels over 0.01 off the plain run's (bilinear taps at another scale round differently)
        for (int pass = 1; pass < 3; ++pass) {
            const std::vector<float> h = depths(halves[pass]);
            check(!plainHalf.empty() && h.size() == plainHalf.size(), "half-size readbacks match shape and are finite");
            for (size_t i = 0; i < h.size() && i < plainHalf.size(); ++i)
                off[pass] += std::abs(h[i] - plainHalf[i]) > 0.01f;
        }
        char halfWhat[256];
        std::snprintf(halfWhat, sizeof(halfWhat),
                      "the half-size reader: %zu of %zu texels off the plain run's; the control (ac_sample_scale=0): %zu off",
                      off[1], plainHalf.size(), off[2]);
        check(!plainHalf.empty() && halves[1].size() == halves[0].size() && halves[2].size() == halves[0].size() &&
                  off[1] == 0 && off[2] > plainHalf.size() / 4,
              halfWhat);
    }
    // ac_sample_scale_fail=1 (the twin bound with scale 1, repairing nothing): squeezed with the twin, the stretch takes
    // over and is verified; then ac_sample_scale=0: 0.3.6's stretch alone (no twin, no "not read").
    for (int pass = 0; pass < 2; ++pass) {
        const size_t before = log_text().size();
        WritePrivateProfileStringW(L"mod_ac", pass == 0 ? L"ac_sample_scale_fail" : L"ac_sample_scale", pass == 0 ? L"1" : L"0",
                                   ini.c_str());
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        Game v;
        v.d = device.Get();
        v.c = context.Get();
        v.W = W;
        v.H = H;
        check(v.make() && widened(host, v.depth.Get(), wc), "a fresh game: widened targets");
        for (int f = 0; f < 40; ++f) {
            v.frame();
            a->frame_end();
        }
        const std::vector<uint8_t> fin = v.read(v.finalTex[0].Get());
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", pass == 0 ? L"ac_sample_scale_fail" : L"ac_sample_scale", nullptr, ini.c_str());
        const std::string l = log_text().substr(before);
        const auto lHas = [&](const char* s) { return l.find(s) != std::string::npos; };
        size_t off = 0;
        for (size_t i = 0; i < fin.size() && i < stock.size(); ++i)
            off += fin[i] != stock[i];
        char passWhat[320];
        if (pass == 0) {
            std::snprintf(passWhat, sizeof(passWhat), "ac_sample_scale_fail=1: rescaled, measured squeezed with the twin, "
                                                      "the stretch takes over and is verified (%zu of %zu final bytes off "
                                                      "the plain run's)",
                          off, fin.size());
            check(lHas("=> RESCALED (its sample-scale twin, verifying): its draws use its sample-scale twin") &&
                      lHas("(try 1, with its sample-scale twin): ") &&
                      lHas("=> STRETCHED (verifying): the twin didn't correct it: the fallback, its draws read W0's "
                           "stretched copy of each widened source from now on") &&
                      lHas("(try 1, with the stretch): ") && lHas("=> STRETCHED (verified 1:1)"),
                  passWhat);
        } else {
            std::snprintf(passWhat, sizeof(passWhat), "ac_sample_scale=0: 0.3.6's stretch alone (verified), no twin, the "
                                                      "post pass measured like any candidate (%zu of %zu final bytes off)",
                          off, fin.size());
            check(lHas("ac_sample_scale 0") &&
                  lHas("=> STRETCHED (verifying): its draws read W0's stretched copy of each widened source from now on") &&
                      lHas("=> STRETCHED (verified 1:1)") && !lHas("RESCALED") && !lHas("NOT READ") &&
                      !lHas("its sample-scale twin"),
                  passWhat);
        }
    }
#endif
#if SQVFR_AC_W0_CSP == 2
    // 0.3.5's trigger kept for comparison (ac_stretch_measure=0): the real width found in the reader's constants turns
    // the stretch on (no candidate measured); the final still the plain run's.
    {
        const size_t beforeOldPath = log_text().size();
        WritePrivateProfileStringW(L"mod_ac", L"ac_stretch_measure", L"0", ini.c_str());
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        for (int f = 0; f < 12; ++f) {
            g.frame();
            a->frame_end();
        }
        const std::vector<uint8_t> oldPath = g.read(g.finalTex[0].Get());
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_stretch_measure", nullptr, ini.c_str());
        const std::string l = log_text().substr(beforeOldPath);
        check(oldPath == stock && l.find("'s constants hold the REAL width: path STRETCH (its draws read W0's stretched "
                                         "copy of the eye's part)") != std::string::npos &&
                  l.find("path STRETCH active (its constants hold the real width): t1 (R32_TYPELESS x4, the eye's 200x160 "
                         "stretched over 360x160)") != std::string::npos &&
                  l.find("stretch candidate") == std::string::npos,
              "ac_stretch_measure=0: 0.3.5's trigger (the real width in the constants) binds the stretched copy, no "
              "candidate measured, the final the plain run's");
    }
#endif
#if SQVFR_AC_W0_CSP == 3
    // The candidates' shaders: their identity (the hash the log names them by) and, with ac_dump_shaders=1, their
    // bytecode written by the core, byte for byte.
    {
        const auto hash_of = [](const std::vector<uint8_t>& code) {
            uint64_t h = 0;
            if (code.size() >= 12)
                std::memcpy(&h, code.data() + 4, 8);
            return h;
        };
        const auto name_of = [](uint64_t h) {
            char n[17];
            sqvfr::multi_view_shader_name(h, n);
            return std::string(n);
        };
        const auto file_bytes = [](const std::wstring& path) {
            std::vector<uint8_t> b;
            FILE* f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"rb") == 0 && f) {
                uint8_t buffer[4096];
                for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), f)) > 0;)
                    b.insert(b.end(), buffer, buffer + n);
                std::fclose(f);
            }
            return b;
        };
        const std::vector<uint8_t> vsCode = compile("VsTexel", "vs_5_0"), psCode = compile("TexelCopy", "ps_5_0");
        sqvfr::MultiViewShaderIdentity id;
        UINT size = sizeof(id);
        check(SUCCEEDED(g.texelPs->GetPrivateData(sqvfr::kMultiViewShaderIdentity, &size, &id)) &&
                  id.hash == hash_of(psCode),
              "the side pass's pixel shader carries its identity: the hash of its bytecode");
        const std::wstring dir = simqvfr::captures_directory() + L"\\shaders\\";
        const std::string vsName = name_of(hash_of(vsCode)), psName = name_of(hash_of(psCode));
        const std::wstring vsFile = dir + L"vs-" + std::wstring(vsName.begin(), vsName.end()) + L".dxbc",
                           psFile = dir + L"ps-" + std::wstring(psName.begin(), psName.end()) + L".dxbc";
        check(file_bytes(vsFile) == vsCode && file_bytes(psFile) == psCode &&
                  host.multi_view_shaders_count(SQVFR_MVS_COUNT_SHADERS_DUMPED) > 0,
              "ac_dump_shaders=1: the side pass's vertex and pixel shaders written to the captures folder's shaders "
              "folder (vs-/ps-<hash>.dxbc), identical to their creation bytes");
        const std::string l = log_text().substr(logStart);
        check(l.find(": PS " + psName + " [ld2dms") != std::string::npos &&
                  l.find(" VS " + vsName + " [resinfo, resinfo on MS") != std::string::npos,
              "the candidate's line names its shaders by hash, the VS's facts: resinfo on a multisampled texture");
    }
    // A second session (the candidates learned again) with a reader that clamps its texel to the asked width: squeezed,
    // the stretch doesn't correct it (past the clamp it reads one texel): the stretch off again, CHECK.
    {
        const size_t beforeClamp = log_text().size();
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        Game cl;
        cl.d = device.Get();
        cl.c = context.Get();
        cl.W = W;
        cl.H = H;
        cl.clamp = true;
        check(cl.make() && widened(host, cl.depth.Get(), wc), "the clamping reader's game: widened targets");
        for (int f = 0; f < 605; ++f) {
            cl.frame();
            a->frame_end();
        }
        a->session_destroyed();
        const std::string l = log_text().substr(beforeClamp);
        const auto lHas = [&](const char* t) { return l.find(t) != std::string::npos; };
        check(lHas("=> STRETCHED (verifying): its draws read W0's stretched copy of each widened source from now on") &&
                  lHas("stretch did not correct candidate 1 (eye 0 side pass, R32_FLOAT x1 200x160 <- t1 R32_FLOAT view of "
                       "a widened R32_TYPELESS x4 360x160 (asked 200x160) (one value a texel)): measure at scene frame ") &&
                  lHas("=> the stretch OFF again: REVERTED (the stretch didn't correct it: CHECK)"),
              "the clamping reader: measured squeezed, stretched, measured again not 1:1: reverted");
        check(lHas("stretch candidate 2: ") && lHas("=> FINE (1:1, untouched)"),
              "the second session learned its candidates again (the resolve judged 1:1 again)");
        check(lHas(" 0 dropped, stretch candidates 1 fine / 0 stretched / 0 undecided / 1 reverted -> CHECK (") &&
                  lHas("1 stretch candidates squeezed and not corrected by the stretch (\"stretch did not correct\")"),
              "its verdict: CHECK, the reverted candidate named");
    }
#endif
#if !SQVFR_AC_W0_ADOPT && !SQVFR_AC_W0_CSP
    // 0.3.3's rule (ac_widen_any_bind=0: render targets and depths only): CSP's read-only copy of the depth stays at the
    // asked size, so its CopyResource from the widened depth is one D3D11 drops: the copy is stale, the mid-scene check
    // (the process's scene frame 900 falls in this session) FAILS, and the copy is said as one W0 can't do. Then the copy
    // handling end to end on the textures the plain run made (as asked, drawable): a CopyResource from the widened depth
    // into the plain run's depth, and a ResolveSubresource from the widened scene into the plain run's resolve target,
    // each replaced by W0's own.
    const size_t beforeOld = log_text().size();
    WritePrivateProfileStringW(L"mod_ac", L"ac_widen_any_bind", L"0", ini.c_str());
    a->d3d11_session(device.Get());
    a->views_offered(W, H);
    Game old;
    old.d = device.Get();
    old.c = context.Get();
    old.W = W;
    old.H = H;
    check(old.make() && widened(host, old.depth.Get(), wc) && !widened(host, old.cspCopy.Get(), wc),
          "ac_widen_any_bind=0: the depth widened, CSP's read-only copy (bind SHADER_RESOURCE only) not");
    // Past the process's scene frame 1800 (ac_save's first dust frame; this session starts at 623) and a few frames on
    // for the saves to be read back and written.
    for (int f = 0; f < 1190; ++f) {
        old.frame();
        a->frame_end();
    }
    const std::vector<uint8_t> oldFinal = old.read(old.finalTex[0].Get());
    size_t oldDiffer = 0;
    for (size_t i = 0; i < oldFinal.size() && i < stock.size(); ++i)
        oldDiffer += oldFinal[i] != stock[i];
    char oldWhat[256];
    std::snprintf(oldWhat, sizeof(oldWhat), "ac_widen_any_bind=0: CSP's copy is stale (its CopyResource dropped), %zu of "
                                            "%zu bytes of the final differ from the plain run's",
                  oldDiffer, oldFinal.size());
    check(oldDiffer > oldFinal.size() / 8, oldWhat);
    // A copy into a drawable texture of the asked size: replaced, exact (the same pass reads it as it read the plain run's
    // own depth, which holds the same scene).
    const std::vector<uint8_t> expected = plain.depth_pass(plain.depthSrv.Get());
    context->ClearDepthStencilView(plain.dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
    const std::vector<uint8_t> cleared = plain.depth_pass(plain.depthSrv.Get());
    context->CopyResource(plain.depth.Get(), old.depth.Get());
    const std::vector<uint8_t> copied = plain.depth_pass(plain.depthSrv.Get());
    check(!expected.empty() && cleared != expected && copied == expected,
          "a CopyResource from the widened depth into a drawable depth of the asked size: replaced by W0's, the eye's "
          "part exact (the cleared depth refilled byte for byte)");
    // A resolve from the widened scene into a target of the asked size: replaced; against ResolveSubresource of the same
    // scene from the plain run's (unwidened) target.
    D3D11_TEXTURE2D_DESC rd = {W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> ours, theirs;
    device->CreateTexture2D(&rd, nullptr, &ours);
    device->CreateTexture2D(&rd, nullptr, &theirs);
    context->ResolveSubresource(ours.Get(), 0, old.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
    context->ResolveSubresource(theirs.Get(), 0, plain.scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
    const std::vector<uint8_t> ra = old.read(ours.Get(), 8), rb = old.read(theirs.Get(), 8);
    int maxUlp = 0;
    size_t zeros = 0;
    for (size_t i = 0; i + 1 < ra.size() && i + 1 < rb.size(); i += 2) {
        const int x = ra[i] | (ra[i + 1] << 8), y = rb[i] | (rb[i + 1] << 8);
        maxUlp = std::max(maxUlp, std::abs(x - y));
        zeros += x == 0;
    }
    char resolveWhat[256];
    std::snprintf(resolveWhat, sizeof(resolveWhat), "a ResolveSubresource from the widened scene into the asked size: "
                                                    "replaced, at most %d ulp of the half floats from D3D11's resolve of "
                                                    "the plain run's (%zu zero halves)",
                  maxUlp, zeros);
    check(!ra.empty() && ra.size() == rb.size() && maxUlp <= 1 && zeros < ra.size() / 4, resolveWhat);
    a->session_destroyed();
    WritePrivateProfileStringW(L"mod_ac", L"ac_widen_any_bind", nullptr, ini.c_str());
    const std::string oldLog = log_text().substr(beforeOld);
    const auto oldHas = [&](const char* s) { return oldLog.find(s) != std::string::npos; };
    check(oldHas("2+ samples, render target or depth only (ac_widen_any_bind 0)") &&
              oldHas("copy: CopyResource R32_TYPELESS x4 360x160 (widened, bind 0x48) -> R32_TYPELESS x4 200x160 (as "
                     "asked, bind 0x8) in eye 0 scene after group 1: CANNOT be copied: destination has bind 0x8, widen it "
                     "(let through, D3D11 drops it)"),
          "ac_widen_any_bind=0: the copy into CSP's read-only copy said as one W0 can't do");
    check(oldHas("self-check result (mid-scene depth copy): ") &&
              oldHas("-> FAIL (the copy isn't the eye's depth at its scale)") &&
              oldHas("(eye 0, W0 changed nothing it reads) reading t1 R32_FLOAT view of R32_TYPELESS x4 200x160 (as "
                     "asked, bind 0x8), against W0's own read of the eye's multisampled depth (R32_TYPELESS x4 360x160 "
                     "(widened, bind 0x48)), its sample 0"),
          "ac_widen_any_bind=0: the mid-scene check, found by what it writes, FAILS (the stale copy)");
    // (0.9.19: the resolve by the game's resolve draw as recorded where the resolve fix had one; a plain average here)
    const bool resolveSaid =
        oldHas(": REPLACED (W0 resolved the eye's part 0,0 200x160 as R16G16B16A16_FLOAT, the samples averaged)") ||
        oldHas(": REPLACED (the game's resolve draw replayed over the eye's part 0,0 200x160)");
    check(oldHas("copy: CopyResource R32_TYPELESS x4 360x160 (widened, bind 0x48) -> R32_TYPELESS x4 200x160 (as asked, "
                 "bind 0x48) in ") &&
              oldHas(": REPLACED (W0 copied the eye's part 0,0 200x160, every sample)") &&
              oldHas("copy: ResolveSubresource R16G16B16A16_FLOAT x4 360x160 (widened, bind 0x28) -> R16G16B16A16_FLOAT x1 "
                     "200x160 (as asked, bind 0x28) in ") &&
              resolveSaid,
          "the copy and the resolve into drawable textures of the asked size said as replaced");
    check(oldHas("ac_save (scene frame 1800, a dust frame): the eye's depth (W0's own read, sample 0) queued, the mid-scene "
                 "depth copy's output (reads t1 R32_FLOAT view of R32_TYPELESS x4 200x160 (as asked, bind 0x8)) queued") &&
              oldHas("save ac-W0-eye-depth-sample0-eye0-scene-frame1800") &&
              oldHas("save ac-W0-mid-scene-depth-copy-eye0-scene-frame1800") &&
              oldHas("save ac-W0-final-eye0-scene-frame1800"),
          "ac_save's dust frame 1800: the eye's depth, the mid-scene copy's output and the final saved");
#endif
#if SQVFR_AC_W0_ADOPT
    // ac_unseen_copy=0: the game's start-up shader reads the widened depth as it is, past the process's scene frame 900
    // (the second check frame): its final is squashed, and the mid-scene check FAILS.
    const size_t beforeOff = log_text().size();
    WritePrivateProfileStringW(L"mod_ac", L"ac_unseen_copy", L"0", ini.c_str());
    a->d3d11_session(device.Get());
    a->views_offered(W, H);
    for (int f = 0; f < 320; ++f) {
        g.frame();
        a->frame_end();
    }
    const std::vector<uint8_t> off = g.read(g.finalTex[0].Get());
    a->session_destroyed();
    WritePrivateProfileStringW(L"mod_ac", L"ac_unseen_copy", nullptr, ini.c_str());
    size_t offDiffer = 0;
    for (size_t i = 0; i < off.size() && i < stock.size(); ++i)
        offDiffer += off[i] != stock[i];
    const std::string offLog = log_text().substr(beforeOff);
    check(offDiffer > off.size() / 8 && offLog.find("left as it is (ac_unseen_copy 0)") != std::string::npos,
          "ac_unseen_copy=0: the unseen reader reads the widened depth as it is, the final squashed");
    check(offLog.find(" grid (scene frame 900): the mid-scene depth copy (B) against the eye's depth (A), 200x160 points: ") !=
                  std::string::npos &&
              offLog.find("-> the copy is the eye's depth squeezed to 0.556 of its width") != std::string::npos,
          "ac_unseen_copy=0: the mid-scene check's grid says the copy is the eye's depth squeezed (200 / 360)");
    check(offLog.find("the mid-scene depth copy (the side pass the soft particles read) (eye 0, its shader never seen "
                      "made, reading the widened depth as it is (ac_unseen_copy 0))") != std::string::npos &&
              offLog.find("self-check result (mid-scene depth copy): ") != std::string::npos &&
              offLog.find("-> FAIL (the copy isn't the eye's depth at its scale)") != std::string::npos &&
              offLog.find("self-check result (post depth copy): ") != std::string::npos,
          "ac_unseen_copy=0: the mid-scene check FAILS (it tests the copy the soft particles read), the post's passes");
#endif
#if SQVFR_AC_W1
    // The main session's W1 lines.
    {
        const std::string l = log_text().substr(logStart, afterMain - logStart);
        const auto lHas = [&](const char* t) { return l.find(t) != std::string::npos; };
        check(lHas("ac: W1: ac_w1 1, ac_w1_instancing 0, ac_w1_ab 1, ac_w1_views_per_draw 0, ac_w1_pixel_twins 1") &&
                  lHas("W1 on (ac_w1 1, session ") && lHas("backend instancing (the service's: instancing"),
              "W1 on: its settings said, the backend on WARP instancing");
        check(lHas("the first doubled draw: eye 0, entry 3, instancing (twice its instances, drawn by W1); viewport 0,0 "
                   "200x160 -> and 200,0 200x160 (the room: x 200..360 of the real 360); scissors 0"),
              "W1's first doubled draw: the game's viewport and the same moved right by the asked width");
        check(lHas("W1 compare result (eye 0, scene colour): B (the room) / A (the eye's part): brightness 1.00000, cell "
                   "median 1.00000") &&
                  lHas("W1 compare result (eye 1, scene colour): ") && lHas("W1 compare result (eye 0, depth): ") &&
                  lHas("W1 compare result (eye 1, depth): ") && lHas("-> PASS (the room is the eye's own picture)") &&
                  !lHas("-> FAIL (the room isn't the eye's picture"),
              "W1's compares (both eyes, colour and depth): the room is the eye's own picture");
        check(lHas("ac mvr: W1: instancing, doubled 100.0% of scene draws (") &&
                  lHas("; eye alone: an A/B frame without it ") && lHas("SV_Position without a twin 0, pixel shaders never seen 0") &&
                  lHas("-> PASS (the room is the eye's own picture; the eye's part stock)") &&
                  lHas(" ms a frame with it, ") && lHas("A/B frames)"),
              "W1's verdict after 600 scene frames: every scene draw doubled, the A/B frames apart, the GPU timed both "
              "ways, PASS");
        check(lHas("pixel-position twins on ") && !lHas("pixel-position twins on 0 doubled") &&
                  lHas(": W1 (instancing): scene draws into the widened targets "),
              "W1: the SV_Position reader drawn by its pixel-position twin; the summary's W1 line");
        check(lHas("ac_save (scene frame 20): eye 0's scene colour, whole (360x160: the eye's part 0..200, then the room") &&
                  lHas("save ac-W1-eye0-scene-and-room-scene-frame20"),
              "ac_save: eye 0's scene colour saved whole (the eye's part and the room side by side)");
    }
    // ac_w1_pixel_twins=0: the room drawn with the game's own pixel shaders: the colour compare must FAIL.
    {
        const size_t before = log_text().size();
        WritePrivateProfileStringW(L"mod_ac", L"ac_w1_pixel_twins", L"0", ini.c_str());
        a->d3d11_session(device.Get());
        a->views_offered(W, H);
        Game n;
        n.d = device.Get();
        n.c = context.Get();
        n.W = W;
        n.H = H;
        check(n.make() && widened(host, n.scene.Get(), wc), "ac_w1_pixel_twins=0: a fresh game, widened targets");
        for (int f = 0; f < 90; ++f) {
            n.frame();
            a->frame_end();
        }
        a->session_destroyed();
        WritePrivateProfileStringW(L"mod_ac", L"ac_w1_pixel_twins", nullptr, ini.c_str());
        const std::string l = log_text().substr(before);
        const auto lHas = [&](const char* t) { return l.find(t) != std::string::npos; };
        check(lHas("W1 compare result (eye 0, scene colour): ") &&
                  lHas("-> FAIL (the room isn't the eye's picture: see the eye-alone reasons in the summary)") &&
                  lHas("W1 compare result (eye 0, depth): ") && lHas("-> PASS (the room is the eye's own picture)") &&
                  lHas("doubled draws whose pixel shader reads SV_Position without a twin") &&
                  lHas("[at the session's end]"),
              "ac_w1_pixel_twins=0: the colour compare FAILS (the check tells), the depth's PASSes, the verdict CHECK");
    }
#endif
    size_t differ = 0;
    for (size_t i = 0; i < wide.size() && i < stock.size(); ++i)
        differ += wide[i] != stock[i];
    char what[256];
    std::snprintf(what, sizeof(what), "the eye's final with the widened buffers (the depth copy by its twin) is the plain "
                                      "run's: %zu of %zu bytes differ",
                  differ, wide.size());
    check(!wide.empty() && wide.size() == stock.size() && differ == 0, what);

    const std::string log = log_text().substr(logStart);
    const auto has = [&](const char* s) { return log.find(s) != std::string::npos; };
#if SQVFR_AC_W0_ADOPT
    check(has("adopted the game's existing D3D11 device at its first CreateVertexShader by ") &&
              has("the session's device was adopted at ") &&
              has("the eye's scene target and depth are widened (200x160 -> 360x160): W0 runs; device: adopted ") &&
              has(": device: adopted "),
          "the adoption, the session's line and the summary say the device was adopted");
#else
    check(has("the eye's scene target and depth are widened (200x160 -> 360x160): W0 runs; device: hooked at creation "),
          "the session's line says the device was hooked at its creation");
#endif
    check(has("ac mvr: the layer offered 200x160 per eye (the periphery's size") &&
              has("made 160 wider and 0 taller (360x160: ac_room_percent 70% of the eye, the focus view 140x112 at the "
                  "launch's layout needing 156 beside it with the margin), GetDesc answering the asked size: armed"),
          "the offered size and the rule armed, its room from the layout");
    check(has("the eye's scene target and depth are widened (200x160 -> 360x160): W0 runs") &&
              has("the eyes' scene binds a widened render target 0: R16G16B16A16_FLOAT x4, asked 200x160, made 360x160") &&
              has("the eyes' scene binds a widened depth: "),
          "the session's lines: the scene target and depth widened, each widened texture named");
#if SQVFR_AC_W0_ADOPT
    check(has("ac mvr: W0: 4 textures widened (+") &&
              has("eye viewports stock, dims twin on 2.00 draws a frame, 0 unhandled size readers, unseen readers 1 "
                  "(copies 2.00 a frame), twins 100.0% of scene draws, the game's copies and resolves on widened textures ") &&
              has(" through / 0 replaced / 0 dropped, stretch candidates 1 fine / 0 stretched / 0 undecided / 0 reverted -> "
                  "PASS (post copy, mid-scene copy, negative control FAIL as it must)"),
          "the verdict after 600 scene frames: PASS, both copies checked, one unseen reader copied twice a frame, the "
          "resolve judged 1:1");
    check(has("unseen reader: pixel shader ") &&
              has("reads a widened multisampled colour, view R32_FLOAT x4 (asked 200x160, made 360x160), at t1 in eye 0 "
                  "side pass, drawing into R32_FLOAT x1 200x160: its asked-size copy bound for its draws") &&
              has("unseen readers (pixel shaders made before the multi-view service saw the device, reading a widened "
                  "multisampled texture): 1 distinct this session: eye 0 side pass reads the colour R32_FLOAT; 1200 "
                  "draws; asked-size copies 1200 made (2.00 a frame), 0 reused, 0 skipped, 0 left as they are "
                  "(ac_unseen_copy 1); the copy's GPU time ") &&
              has("the copy's GPU time - depth, ") && has(" ms colour a copy (the last of "),
          "the unseen reader said once, the summary's copies (two a frame, the GPU time sampled)");
    check(has("the mid-scene depth copy (the side pass the soft particles read) (eye 0, its shader never seen made, "
              "reading W0's asked-size copy)"),
          "the mid-scene check: the unseen reader's draw through the copy");
#elif SQVFR_AC_W0_CSP
    check(has("ac mvr: W0: 4 textures widened (+") &&
              has("eye viewports stock, dims twin on 2.00 draws a frame, 0 unhandled size readers, unseen readers 0 "
                  "(copies 0.00 a frame), twins 100.0% of scene draws, the game's copies and resolves on widened textures ") &&
#if SQVFR_AC_W0_CSP == 1
              has(" through / 0 replaced / 0 dropped, stretch candidates 2 fine / 0 stretched / 0 undecided / 0 reverted -> "
                  "PASS (post copy, mid-scene copy)"),
#elif SQVFR_AC_W0_CSP == 4
              has(" through / 0 replaced / 0 dropped, stretch candidates 1 fine / 0 stretched / 0 undecided / 0 reverted / "
                  "1 rescaled / 1 not read -> PASS (post copy, mid-scene copy, negative control FAIL as it must)"),
#else
              has(" through / 0 replaced / 0 dropped, stretch candidates 1 fine / 1 stretched / 0 undecided / 0 reverted -> "
                  "PASS (post copy, mid-scene copy, negative control FAIL as it must)"),
#endif
          "the verdict after 600 scene frames: PASS, both copies checked (the post's by its twin, the mid-scene CSP-style "
          "reader as fed), no unseen reader");
#if SQVFR_AC_W0_CSP == 1
    check(has("texture widen: d3d11's own ID3D11Texture2D::GetDesc (") &&
              has("texture widen: GetDesc on a widened texture reached d3d11's function past the texture's own vtable "
                  "entry, called by ") &&
              has("past it (the core's \"reached d3d11's function past\" lines name the callers)"),
          "the core hooked GetDesc at the function level, named the caller past the vtable; the summary counts it");
    check(has("ac mvr: stretch candidate 1 (scene frame ") && has("(seen yes, MS-dims mark no), PS ") &&
              has("viewport 0,0 200x160, scissor off (real 360x160, asked 200x160): its constant buffers follow") &&
              has("cb dump stretch candidate 1 (scene frame ") &&
              has("PS cb slot 10 (32 bytes): f 0 0 1 1 200 160 0 0 | i 0 0 1065353216 1065353216 1128792064 1126170624 0 "
                  "0; flags: +16 float 200 = the asked width; +20 float 160 = the height") &&
              has("=> FINE (1:1, untouched)"),
          "the CSP-style reader's constants dumped (gSize the asked width: the function-level GetDesc's answer), "
          "measured 1:1, left alone");
    check(has("the mid-scene depth copy (the side pass the soft particles read) (eye 0, W0 changed nothing it reads) "
              "reading t1 R32_FLOAT view of R32_TYPELESS x4 360x160 (widened, bind 0x8)"),
          "the mid-scene check: the CSP-style reader's draw as the game bound it");
#elif SQVFR_AC_W0_CSP == 4
    check(has(" [sample/gather] VS ") &&
              has("its pixel shader samples it through a Texture2D declaration and has its sample-scale twin (squeezed -> "
                  "the twin, the stretch the fallback)") &&
              has("=> RESCALED (its sample-scale twin, verifying): its draws use its sample-scale twin from now on (the UV "
                  "scaled to the eye's part, no copy)") &&
              has("(try 1, with its sample-scale twin): ") && has("=> RESCALED (its sample-scale twin, verified 1:1)") &&
              has("=> FINE (1:1, untouched)"),
          "the sampling reader measured squeezed, drawn by its sample-scale twin, measured 1:1 with it (verified); the "
          "resolve judged 1:1");
    check(has("eye 0 post, R16G16B16A16_FLOAT x1 200x160 <- t1 R32_FLOAT view of a widened R32_TYPELESS x4 360x160 "
              "(asked 200x160) (one value a texel): its pixel shader declares none of these registers (the core's resource "
              "record), so nothing it draws reads them => NOT READ (its pixel shader doesn't declare the widened source: "
              "fine)"),
          "the post pass that leaves the widened depth bound at t1 and declares t0 alone: NOT READ, never measured");
    check(has("the mid-scene depth copy (the side pass the soft particles read) (eye 0, measured squeezed, drawn by its "
              "sample-scale twin (ac_sample_scale)) reading t1 R32_FLOAT view of R32_TYPELESS x4 360x160"),
          "the mid-scene check: the reader's draw by its sample-scale twin");
    check(has(" judged fine, 0 stretched and verified, 0 stretched and verifying, 0 undecided, 0 reverted; 1 not read, 1 "
              "rescaled by their sample-scale twin and verified, 0 rescaled and verifying, twin draws ") &&
              has("frame (ac_sample_scale 1); stretched draws 0.00 a frame, stretched copies 0.00 made"),
          "the summary: the twin's draws, no stretched copy at all");
    check(host.multi_view_shaders_count(SQVFR_MVS_COUNT_SAMPLE_SCALE_TWINS) > 0 &&
              host.multi_view_shaders_count(SQVFR_MVS_COUNT_SHADER_RESOURCES) > 0,
          "the core made sample-scale twins and resource records (the mod asked for both)");
#else
#if SQVFR_AC_W0_CSP == 2
    check(has("PS cb slot 10 (32 bytes): f 0 0 1 1 360 160 0 0 | i ") &&
              has("; flags: +16 float 360 = the REAL width; +20 float 160 = the height"),
          "the reader fed the real width: its constants (dumped at the candidate's first measure) say so");
#else
    // The headset's case: no width in any constant; the squeeze found by measuring.
    check(has("-> low contrast (under 16 distinct values or no spread): tried again later => undecided (left as it is): "
              "tried again in 30 frames"),
          "the uniform first frames: the candidates not judged, tried again");
    {
        // Every line of the constants dump whole (no line cut by the logger) and short; a VS buffer among them.
        size_t lines = 0, longest = 0, vsLines = 0;
        bool whole = true;
        for (size_t at = log.find("cb dump "); at != std::string::npos; at = log.find("cb dump ", at + 1)) {
            const size_t lineStart = log.rfind('\n', at), end = log.find('\n', at);
            const std::string line = log.substr(lineStart == std::string::npos ? 0 : lineStart + 1,
                                                (end == std::string::npos ? log.size() : end) - (lineStart + 1));
            ++lines;
            longest = std::max(longest, line.size());
            whole = whole && line.find("[cut]") == std::string::npos &&
                    (line.find(" cb slot ") == std::string::npos || line.find(" | i ") != std::string::npos);
            vsLines += line.find(": VS cb slot ") != std::string::npos ? 1 : 0;
        }
        char dumpWhat[256];
        std::snprintf(dumpWhat, sizeof(dumpWhat), "the constants dump: %zu lines, the longest %zu characters, each whole "
                                                  "(floats and int32s), %zu of the vertex stage's buffers",
                      lines, longest, vsLines);
        check(lines >= 6 && longest < 1024 && whole && vsLines >= 1, dumpWhat);
    }
#endif
    check(has("=> STRETCHED (verifying): its draws read W0's stretched copy of each widened source from now on") &&
              has("(try 1, with the stretch): ") && has("=> STRETCHED (verified 1:1)") &&
              has("=> FINE (1:1, untouched)"),
          "the reader measured squeezed, the stretch on, measured 1:1 with it (verified); the resolve judged 1:1");
    check(has("the mid-scene depth copy (the side pass the soft particles read) (eye 0, measured squeezed, reading W0's "
              "stretched copy (ac_depth_copy_fix, ac_stretch_measure)) reading t1 R32_FLOAT view of R32_TYPELESS x4 "
              "360x160"),
          "the mid-scene check: the reader's draw through the stretched copy");
    check(has("draws read W0's stretched copy (") && has("stretch candidates (ac_stretch_measure 1, session ") &&
              has(" judged fine, 1 stretched and verified, 0 stretched and verifying, 0 undecided, 0 reverted;"),
          "the summary counts the stretched draws and the candidates");
#endif
#else
    check(has("ac mvr: W0: 4 textures widened (+") &&
              has("eye viewports stock, dims twin on 4.00 draws a frame, 0 unhandled size readers, unseen readers 0 "
                  "(copies 0.00 a frame), twins 100.0% of scene draws, the game's copies and resolves on widened textures ") &&
              has(" through / 0 replaced / 0 dropped, stretch candidates 1 fine / 0 stretched / 0 undecided / 0 reverted -> "
                  "PASS (post copy, mid-scene copy, negative control FAIL as it must)"),
          "the verdict after 600 scene frames: PASS, both copies checked (each by its twin), no unseen reader, the "
          "resolve judged 1:1");
    check(has("the mid-scene depth copy (the side pass the soft particles read) (eye 0, drawn by its MS-dims twin) "
              "reading t1 R32_FLOAT view of R32_TYPELESS x4 360x160 (widened, bind 0x8), against W0's own read of the "
              "eye's multisampled depth (R32_TYPELESS x4 360x160 (widened, bind 0x48)), its sample 0 at 0,0 200x160"),
          "the mid-scene check (found by what it writes): the side pass's draw by its twin, what it reads, against W0's own "
          "read of the eye's depth");
#endif
    check(has("texture widen: a shader-read-only texture (bind 0x8, usage 0), format 39 x4, asked 200x160, made 360x160"),
          "the core's line for CSP's read-only copy widened: its bind flags and usage");
    check(has("copy: CopyResource R32_TYPELESS x4 360x160 (widened, bind 0x48) -> R32_TYPELESS x4 360x160 (widened, bind "
              "0x8) in eye 0 scene after group 1: through (sizes match)") &&
              has("0 replaced by W0's, 0 DROPPED;"),
          "the per-eye copy into CSP's copy said once, through with matching sizes; the summary's counts");
    check(has("self-check result (mid-scene depth copy): B / A (the MSAA depth's eye part): brightness 1.00000, cell "
              "median 1.00000") &&
              has("self-check result (post depth copy): B / A (the MSAA depth's eye part): brightness 1.00000, cell median "
                  "1.00000") &&
              has("-> PASS (the copy is the eye's own depth)"),
          "the self-checks at scene frame 300: both depth copies are the eye's own depth");
#if SQVFR_AC_W0_CSP != 1
    check(has("self-check result (mid-scene negative control): ") &&
              has("-> FAIL as it must (read as the game bound it, the depth comes out squeezed: the check tells)"),
          "the negative control: the mid-scene draw again without W0's change FAILS");
#endif
    check(has("self-check 1 grid (scene frame 300): the mid-scene depth copy (B) against the eye's depth (A), 200x160 "
              "points: ") &&
              has("-> the copy matches the eye's depth 1:1"),
          "the mid-scene check's grid at scene frame 300: contrast enough, the copy the eye's depth 1:1");
    check(has("mid-scene depth copy (scene frame 300, eye 0 side pass): pixel shader ") &&
              has("post depth copy (scene frame 300, eye 0 post): pixel shader "),
          "the constants of both depth copies dumped at the check frame");
    check(has("summary frame 600: GetDesc on widened textures: d3d11's function hooked (reportAskedDesc at the function "
              "level); "),
          "the summary: GetDesc hooked at the function level");
    check(has("ac_save: eye 0's final at scene frame 20 queued") && has("save ac-W0-final-eye0-scene-frame20"),
          "ac_save: eye 0's final saved at the described frame");
    check(has("cbCamera (eye 0, frame ") && has("screen (+224) 200x160 (= the offered 200x160), near/far (+208/+212) 0.05 / "
                                                "5000"),
          "cbCamera's screen size the offered one");
#if SQVFR_AC_W0_ADOPT || SQVFR_AC_W0_CSP
    const bool dimsSummary = has("dims twin on 1200 draws (2.00 a frame; in ");
#else
    const bool dimsSummary = has("dims twin on 2400 draws (4.00 a frame; in eye 0 scene, a R32_FLOAT x1 eye-size pass");
#endif
    check(has("eye-scene viewports ") && has(", not 0,0 WxH 0;") && has("ResolveSubresource on a widened texture 0") &&
              dimsSummary && has("eye 0 post, a R32_FLOAT x1 eye-size pass"),
          "the summaries: every eye-scene viewport the game's, no resolve of a widened texture, the dims twin's passes");
    const size_t described = log.find("described (scene frame 20, ac_probe_at)");
    check(described != std::string::npos &&
              log.find("[scene eye 0 group 1]", described) != std::string::npos &&
              log.find("[side eye 0 after group 1]", described) != std::string::npos &&
              log.find("[post eye 0]", described) != std::string::npos,
          "ac_probe_at: the driving frame described, each pass marked with the tracker's place");
    check(has("ac_widen 0: the eye-size multisampled textures made as the game asks") &&
              has("texture widen: the rule cleared"),
          "ac_widen=0 at the next session: the rule cleared");
    check(!has("an exception in"), "no exception in any observer");
#if SQVFR_AC_W0_CSP == 3
    {
        std::error_code ec;
        std::filesystem::remove_all(shadersDir, ec);  // the game-like shaders' bytecode not left behind
    }
#endif
    DeleteFileW(ini.c_str());
    return test_result();
}
