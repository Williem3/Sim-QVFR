// Assetto Corsa's mod (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks, stage
// W4 (mod 0.7.0, ac_w2=1 ac_w3=1 ac_w4=1): a synthetic frame with Assetto Corsa's post chain as the capture showed it
// (sim-qvfr-local\ac\reports\w4-post-chain.md): per eye, the scene (a patterned background, a bright "window" across the
// focus box's left edge, a screen-space plane, and the HUD: a quad sampling a UI texture, drawn in the scene) into the
// widened multisampled targets; then the post: a tone-weighted resolve (SV_Position, its weight in cbData), a brightness
// and sRGB pass, YEBIS's input copy, a glare layer at half size (a bright pass and a blur), the tone pass (drawn
// indexed from a vertex buffer whose TEXCOORDs are the eye UV twice, a vignette's coordinates, the 1x1 exposure's and the
// 4x4 dither's: a saturation matrix, a tone curve, the glare screen-blended, gamma, dither) into an 8-bit typeless
// target, and the final (a fade to a colour from two 1x1 textures) into the eye's 8-bit final, copied into its view's
// swapchain image (OpenComposite's copy). The shaders' identities are given the mod by ac_w4_shaders. Checked:
//  - W4: the atlas's focus picture (view 0) against a REFERENCE that runs the same chain on a true focus-density render
//    (the whole eye drawn at twice the size, its own glare, cropped where the focus box is): within tight 8-bit bounds;
//    the seam (W3's measure on the atlas: the focus picture's rim against the eye's final there) within W3's rule;
//  - the log: the chain recognised, the replay checks PASS, W3's compares PASS, the split lines, the W4 verdict PASS;
//  - a chain the mod doesn't know (a wrong tone hash) with ac_w4_structure=0: the fall-back said, W3's transfer composed;
//  - ac_w4=0: W3's transfer as before (no W4 line), its error against the same reference larger than W4's;
// 0.8.0:
//  - no shader named (the real game's hashes, none of which is WARP's): every pass recognised by its STRUCTURE, the chain
//    shown only after a replay check proved it (W3's transfer before, the reason counted), then replayed;
//  - the resolve by the game's ResolveSubresource (the W4 run's 49 frames): taken as the resolve, replayed by W4's box
//    average, the replay checks PASS, counted;
//  - W5 (ac_w5=1) with one scene plane drawn by DrawInstancedIndirect inside the focus box (instancing on WARP: it can't
//    double it): redrawn for the focus view, W3's compares PASS, the W5 verdict PASS naming the kind; with ac_w5=0 the
//    plane is missing from the focus view: W3's scene compare FAILS and the indirect draw is counted eye alone.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/game.h"
#include "games/ac/mod_w3_logic.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/plugin_adapter.h"
#include "quad/views4_layout.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kShaders[] = R"(
cbuffer Camera : register(b0) { float4 cam[20]; };
cbuffer Obj : register(b1) { float4 rectXY; float4 zTone; };  // zTone: z, tone, seed, kind (0 pattern, 1 bright, 2 HUD)
Texture2D<float4> uiTex : register(t0);
SamplerState uiSam : register(s0);
struct V { float4 pos : SV_Position; float2 world : TEXCOORD0; float2 tc : TEXCOORD1; };
V VsPlane(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1)};
    float2 t = c[id];
    float x = lerp(rectXY.x, rectXY.z, t.x), y = lerp(rectXY.y, rectXY.w, t.y), z = zTone.x;
    float n = cam[13].x, f = cam[13].y;
    V v;
    v.pos = float4(cam[4].x * x + cam[4].z * z, cam[5].y * y + cam[5].z * z, f / (f - n) * z - n * f / (f - n), z);
    v.world = float2(x, y);
    v.tc = float2(t.x, 1 - t.y);
    return v;
}
float4 PsPlane(V v) : SV_Target {
    if (zTone.w > 1.5)
        return float4(uiTex.Sample(uiSam, v.tc).rgb * zTone.y, 1);
    if (zTone.w > 0.5)
        return float4(zTone.y, zTone.y * 0.9, zTone.y * 0.7, 1);
    float s = 0.5 + 0.5 * sin(v.world.x * 9 + zTone.z) * cos(v.world.y * 7 - zTone.z);
    return float4(s * 0.8 + 0.02, s * 0.5 + 0.05, (1 - s) * 0.6 + 0.01, 1) * zTone.y;
}
float4 PsScreen(V v) : SV_Target {
    float2 uv = v.pos.xy / cam[14].xy;
    return float4(uv.x * 1.5, uv.y, 0.3, 1);
}
// The post. Full-screen triangles: SV_Position then TEXCOORD0 (the resolve, the brightness pass, the glare), TEXCOORD0
// then SV_Position (YEBIS's input pass), or from a vertex buffer (the tone pass, the final).
struct PT { float4 pos : SV_Position; float4 uv : TEXCOORD0; };
PT VsFullTex(uint id : SV_VertexID) {
    PT o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = float4(uv, 0, 0);
    return o;
}
struct UT { float4 uv : TEXCOORD0; float4 pos : SV_Position; };
UT VsUvFirst(uint id : SV_VertexID) {
    UT o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = float4(uv, 0, 0);
    return o;
}
cbuffer cbData : register(b10) { float4 data; };
Texture2DMS<float4> msColour : register(t0);
float4 PsResolveW(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    int2 q = int2(p.xy);
    float4 acc = 0;
    for (int s = 0; s < 4; ++s) {
        float4 c = max(msColour.Load(q, s), 0);
        acc.rgb += c.rgb / (c.rgb + data.x);
        acc.a += c.a;
    }
    acc *= 0.25;
    return float4(acc.rgb * data.x / max(1 - acc.rgb, 1e-5), acc.a);
}
Texture2D<float4> tA : register(t0);
Texture2D<float4> tB : register(t1);
Texture2D<float4> tC : register(t2);
Texture2D<float4> tD : register(t3);
SamplerState s0 : register(s0);
SamplerState s1 : register(s1);
SamplerState s2 : register(s2);
SamplerState s3 : register(s3);
float4 PsBright(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    float3 c = max(tA.SampleLevel(s0, uv.xy, 0).rgb * data.x, 0);
    float3 e = c < 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055;
    return float4(e, 1);
}
cbuffer Yebis : register(b0) {
    float4 modulate; float4 m0; float4 m1; float4 m2; float4 g0; float4 g1; float4 g2;
    float4 tonemap;  // x: max mapping, y: the curve's second term, z: gamma
    float4 misc;     // z: the dither's scale, w: its offset
};
// Another setup's extra per-pixel effect (Custom Shaders Patch's extra effects, a weather mod's post): a saturation
// lift, reading its input at its pixel (SV_Position then TEXCOORD0, as Custom Shaders Patch's passes).
float4 PsEffect(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    float4 c = tA.Load(int3(p.xy, 0));
    float l = dot(c.rgb, float3(0.3, 0.59, 0.11));
    return float4(max(lerp(l.xxx, c.rgb, 1.2), 0) * 0.95, c.a);
}
// ... or a vignette by its own UV (a screen-position effect: W4's replay can't place it, its check must refuse it).
float4 PsVig(float4 uv : TEXCOORD0) : SV_Target {
    float4 c = tA.SampleLevel(s0, uv.xy, 0);
    float2 d = uv.xy - 0.5;
    return float4(c.rgb * saturate(1 - 1.5 * dot(d, d)), c.a);
}
float4 PsInput(float4 uv : TEXCOORD0) : SV_Target {
    float a = tA.SampleLevel(s0, uv.xy, 0).a;
    return float4(tB.SampleLevel(s1, uv.xy, 0).rgb * modulate.rgb, a);
}
cbuffer Blur : register(b2) { float4 dir; };
float4 PsGlareDown(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    float3 c = tA.SampleLevel(s0, uv.xy, 0).rgb;
    return float4(max(c - 1.0, 0) * 0.3, 1);
}
float4 PsBlur(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target {
    float2 d = dir.xy * float2(0.006, 0.0075);  // (UV: the same extent on the screen at any size, as YEBIS's levels)
    float3 s = 0;
    for (int i = -8; i <= 8; ++i)
        s += tA.SampleLevel(s0, uv.xy + d * i, 0).rgb;
    return float4(s / 17, 1);
}
struct VIn5 { float2 pos : POSITION; float2 t0 : TEXCOORD0; float2 t1 : TEXCOORD1; float2 t2 : TEXCOORD2;
              float2 t3 : TEXCOORD3; float2 t4 : TEXCOORD4; };
struct T5 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;
            float4 t4 : TEXCOORD4; float4 pos : SV_Position; };
T5 VsVb5(VIn5 i) {
    T5 o;
    o.pos = float4(i.pos, 0.1, 1);
    o.t0 = float4(i.t0, 0, 0); o.t1 = float4(i.t1, 0, 0); o.t2 = float4(i.t2, 0, 0); o.t3 = float4(i.t3, 0, 0);
    o.t4 = float4(i.t4, 0, 0);
    return o;
}
struct P5 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 t4 : TEXCOORD4; };
float4 PsTone(P5 i) : SV_Target {
    float vig = pow(saturate(1 - dot(i.t2.xy, i.t2.xy)), 4);
    float3 ex = tC.SampleLevel(s2, i.t3.xy, 0).rgb * 2.0;
    float3 s = tA.SampleLevel(s0, i.t0.xy, 0).rgb * ex;
    float3 x = float3(dot(m0.xyz, s), dot(m1.xyz, s), dot(m2.xyz, s)) * vig;
    float3 e = exp(-max(x, 0.000061) * tonemap.x);
    float3 T = saturate((1 - e) * (1 - e * tonemap.y) * (1 - e * tonemap.y));
    float3 g = tB.SampleLevel(s1, i.t1.xy, 0).rgb * ex;
    float3 G = saturate(float3(dot(g0.xyz, g), dot(g1.xyz, g), dot(g2.xyz, g)));
    float3 o = pow(min(T + (1 - T) * G, 1), tonemap.z);
    float d = tD.SampleLevel(s3, i.t4.xy, 0).r;
    return float4(o + d * misc.z + misc.w, 1);
}
struct VIn4 { float2 pos : POSITION; float2 t0 : TEXCOORD0; float2 t1 : TEXCOORD1; float2 t2 : TEXCOORD2; float2 t3 : TEXCOORD3; };
struct T4 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 pos : SV_Position; };
T4 VsVb4(VIn4 i) {
    T4 o;
    o.pos = float4(i.pos, 0.1, 1);
    o.t0 = float4(i.t0, 0, 0); o.t1 = float4(i.t1, 0, 0); o.t2 = float4(i.t2, 0, 0); o.t3 = float4(i.t3, 0, 0);
    return o;
}
struct P4 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; };
float4 PsFinal(P4 i) : SV_Target {
    float3 a = tA.SampleLevel(s0, i.t0.xy, 0).rgb;
    float3 fc = tB.SampleLevel(s1, i.t1.xy, 0).rgb;
    float fa = saturate(tC.SampleLevel(s2, i.t2.xy, 0).r);
    return float4(lerp(fc, a, fa), 1);
}
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_w4", nullptr, nullptr, entry, profile, 0, 0, &code, &errors))) {
        if (errors)
            std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

// The service's name of a shader: its DXBC checksum's first two words (sqvfr::multi_view_shader_name).
std::string shader_name(const std::vector<uint8_t>& code) {
    uint32_t w[2] = {};
    if (code.size() >= 12)
        std::memcpy(w, code.data() + 4, 8);
    char s[17];
    std::snprintf(s, sizeof(s), "%08x%08x", w[0], w[1]);
    return s;
}

constexpr float kEye[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
constexpr float kNear = 0.05f, kFar = 5000.0f;
// The planes: x0, y0, x1, y1, z, tone, seed, kind (0 pattern, 1 bright window, 2 the HUD's UI texture, 3 screen-space).
constexpr float kPlanes[5][8] = {{-4, -4, 4, 4, 2.5f, 1.0f, 0.3f, 0},
                                 {-1.4f, -0.4f, -0.9f, 0.6f, 2.0f, 9.0f, 0, 1},
                                 {-0.35f, -0.3f, 0.25f, 0.2f, 1.2f, 1.4f, 1.7f, 0},
                                 {0.05f, -0.15f, 0.4f, 0.35f, 1.6f, 1.0f, 0.0f, 3},
                                 {-0.2f, -0.5f, 0.1f, -0.25f, 1.0f, 1.3f, 0, 2}};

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

struct Gpu {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    ComPtr<ID3D11VertexShader> planeVs, fullVs, uvFirstVs, vb5Vs, vb4Vs;
    ComPtr<ID3D11PixelShader> planePs, screenPs, resolvePs, brightPs, inputPs, downPs, blurPs, tonePs, finalPs;
    ComPtr<ID3D11PixelShader> effectPs, vigPs;  // issue 126: another setup's extra effect
    ComPtr<ID3D11InputLayout> layout5, layout4;
    ComPtr<ID3D11Buffer> camera, obj, cbData[2], yebis, blur[2], args;
    ComPtr<ID3D11SamplerState> linClamp, pointClamp, pointWrap;
    ComPtr<ID3D11Texture2D> ui, exposure, dither, fadeColour, fadeAlpha;
    ComPtr<ID3D11ShaderResourceView> uiSrv, exposureSrv, ditherSrv, fadeColourSrv, fadeAlphaSrv;
    std::string names[5];  // resolve, brightness, input, tone, final
    bool make() {
        const auto pv = compile("VsPlane", "vs_5_0"), fv = compile("VsFullTex", "vs_5_0"), uvv = compile("VsUvFirst", "vs_5_0"),
                   v5 = compile("VsVb5", "vs_5_0"), v4 = compile("VsVb4", "vs_5_0"), pp = compile("PsPlane", "ps_5_0"),
                   sp = compile("PsScreen", "ps_5_0"), rp = compile("PsResolveW", "ps_5_0"),
                   bp = compile("PsBright", "ps_5_0"), ip = compile("PsInput", "ps_5_0"), dp = compile("PsGlareDown", "ps_5_0"),
                   blp = compile("PsBlur", "ps_5_0"), tp = compile("PsTone", "ps_5_0"),
                   fp = compile("PsFinal", "ps_5_0"), ep = compile("PsEffect", "ps_5_0"),
                   vg = compile("PsVig", "ps_5_0");
        for (const auto* b : {&pv, &fv, &uvv, &v5, &v4, &pp, &sp, &rp, &bp, &ip, &dp, &blp, &tp, &fp, &ep, &vg})
            if (b->empty())
                return false;
        names[0] = shader_name(rp);
        names[1] = shader_name(bp);
        names[2] = shader_name(ip);
        names[3] = shader_name(tp);
        names[4] = shader_name(fp);
        bool ok = SUCCEEDED(d->CreateVertexShader(pv.data(), pv.size(), nullptr, &planeVs)) &&
                  SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
                  SUCCEEDED(d->CreateVertexShader(uvv.data(), uvv.size(), nullptr, &uvFirstVs)) &&
                  SUCCEEDED(d->CreateVertexShader(v5.data(), v5.size(), nullptr, &vb5Vs)) &&
                  SUCCEEDED(d->CreateVertexShader(v4.data(), v4.size(), nullptr, &vb4Vs)) &&
                  SUCCEEDED(d->CreatePixelShader(pp.data(), pp.size(), nullptr, &planePs)) &&
                  SUCCEEDED(d->CreatePixelShader(sp.data(), sp.size(), nullptr, &screenPs)) &&
                  SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
                  SUCCEEDED(d->CreatePixelShader(bp.data(), bp.size(), nullptr, &brightPs)) &&
                  SUCCEEDED(d->CreatePixelShader(ip.data(), ip.size(), nullptr, &inputPs)) &&
                  SUCCEEDED(d->CreatePixelShader(dp.data(), dp.size(), nullptr, &downPs)) &&
                  SUCCEEDED(d->CreatePixelShader(blp.data(), blp.size(), nullptr, &blurPs)) &&
                  SUCCEEDED(d->CreatePixelShader(tp.data(), tp.size(), nullptr, &tonePs)) &&
                  SUCCEEDED(d->CreatePixelShader(fp.data(), fp.size(), nullptr, &finalPs)) &&
                  SUCCEEDED(d->CreatePixelShader(ep.data(), ep.size(), nullptr, &effectPs)) &&
                  SUCCEEDED(d->CreatePixelShader(vg.data(), vg.size(), nullptr, &vigPs));
        const D3D11_INPUT_ELEMENT_DESC e5[6] = {{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                {"TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                {"TEXCOORD", 4, DXGI_FORMAT_R32G32_FLOAT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0}};
        ok = ok && SUCCEEDED(d->CreateInputLayout(e5, 6, v5.data(), v5.size(), &layout5)) &&
             SUCCEEDED(d->CreateInputLayout(e5, 5, v4.data(), v4.size(), &layout4));
        const D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC ob = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC db = {16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        const D3D11_BUFFER_DESC yb = {144, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        ok = ok && SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &obj)) &&
             SUCCEEDED(d->CreateBuffer(&db, nullptr, &cbData[0])) && SUCCEEDED(d->CreateBuffer(&db, nullptr, &cbData[1])) &&
             SUCCEEDED(d->CreateBuffer(&yb, nullptr, &yebis)) && SUCCEEDED(d->CreateBuffer(&db, nullptr, &blur[0])) &&
             SUCCEEDED(d->CreateBuffer(&db, nullptr, &blur[1]));
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = ok && SUCCEEDED(d->CreateSamplerState(&sd, &linClamp));
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        ok = ok && SUCCEEDED(d->CreateSamplerState(&sd, &pointClamp));
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        ok = ok && SUCCEEDED(d->CreateSamplerState(&sd, &pointWrap));
        // The UI texture (the HUD's: bars and digits-like blocks with an outline), the 1x1 exposure (0.5: x1), the 4x4
        // Bayer dither, the fade's colour and alpha (0.9).
        std::vector<uint32_t> uiPx(128 * 64);
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 128; ++x) {
                const bool block = ((x / 6) % 3 != 2) && ((y / 9) % 2 == 0) && x > 4 && x < 124 && y > 4 && y < 60;
                const bool edge = x < 2 || y < 2 || x > 125 || y > 61;
                uiPx[static_cast<size_t>(y) * 128 + x] = edge ? 0xff40c0ffu : block ? 0xffffffffu : 0xff201810u;
            }
        const uint32_t exposurePx = 0x80808080u, fadeColourPx = 0xff001a33u, fadeAlphaPx = 0xffe5e5e5u;
        const uint8_t bayer[16] = {7, 135, 39, 167, 199, 71, 231, 103, 55, 183, 23, 151, 247, 119, 215, 87};
        std::vector<uint32_t> ditherPx(16);
        for (int i = 0; i < 16; ++i)
            ditherPx[static_cast<size_t>(i)] = 0xff000000u | bayer[i];
        const auto tex = [&](UINT w, UINT h, const uint32_t* px, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11ShaderResourceView>& v) {
            const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                                             D3D11_BIND_SHADER_RESOURCE, 0, 0};
            const D3D11_SUBRESOURCE_DATA sd2 = {px, w * 4, 0};
            return SUCCEEDED(d->CreateTexture2D(&td, &sd2, &t)) && SUCCEEDED(d->CreateShaderResourceView(t.Get(), nullptr, &v));
        };
        // W5's indirect draw: a plane's six vertices, one instance (DrawInstancedIndirect's arguments).
        const UINT argv[4] = {6, 1, 0, 0};
        const D3D11_BUFFER_DESC ab = {sizeof(argv), D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
        const D3D11_SUBRESOURCE_DATA ad = {argv, 0, 0};
        ok = ok && SUCCEEDED(d->CreateBuffer(&ab, &ad, &args));
        ok = ok && tex(128, 64, uiPx.data(), ui, uiSrv) && tex(1, 1, &exposurePx, exposure, exposureSrv) &&
             tex(4, 4, ditherPx.data(), dither, ditherSrv) && tex(1, 1, &fadeColourPx, fadeColour, fadeColourSrv) &&
             tex(1, 1, &fadeAlphaPx, fadeAlpha, fadeAlphaSrv);
        return ok;
    }
    bool texture(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t));
    }
    void put(ID3D11Buffer* b, const void* p, size_t n) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, p, n);
            c->Unmap(b, 0);
        }
    }
    void planes(const float (&cam)[80], bool indirect = false) {
        c->UpdateSubresource(camera.Get(), 0, nullptr, cam, 0, 0);
        ID3D11Buffer* cbs[2] = {camera.Get(), obj.Get()};
        c->VSSetConstantBuffers(0, 2, cbs);
        c->PSSetConstantBuffers(0, 2, cbs);
        c->PSSetShaderResources(0, 1, uiSrv.GetAddressOf());
        c->PSSetSamplers(0, 1, linClamp.GetAddressOf());
        c->IASetInputLayout(nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(planeVs.Get(), nullptr, 0);
        for (const auto& p : kPlanes) {
            c->UpdateSubresource(obj.Get(), 0, nullptr, p, 0, 0);
            c->PSSetShader(p[7] > 2.5f ? screenPs.Get() : planePs.Get(), nullptr, 0);
            if (indirect && &p == &kPlanes[2])  // (W5: the plane inside the focus box, drawn indirectly)
                c->DrawInstancedIndirect(args.Get(), 0);
            else
                c->Draw(6, 0);
        }
        ID3D11ShaderResourceView* none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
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

// The game at an eye of W x H: its targets, the vertex buffers of its tone pass and final (the TEXCOORDs as functions
// of the eye UV, as YEBIS's), the frame (eyes drawn right eye first: its eye 0 is view 1).
struct Game {
    Gpu* g = nullptr;
    UINT W = 0, H = 0;
    int viewOf[2] = {1, 0};
    bool swapImages = true;
    ComPtr<ID3D11Texture2D> scene, depth, res, bri, yin, glare[2], tone, finalTex[2], swap[2][3], ext;
    ComPtr<ID3D11RenderTargetView> sceneRtv, resRtv, briRtv, yinRtv, glareRtv[2], toneRtv, finalRtv[2], extRtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resSrv, briSrv, yinSrv, glareSrv[2], toneSrv, extSrv;
    ComPtr<ID3D11Buffer> vb5, vb4, ib;
    int frames = 0;
    bool hwResolve = false;  // 0.8.0: the resolve by ResolveSubresource (no resolve pass)
    bool indirect = false;   // W5: a scene plane by DrawInstancedIndirect
    // issue 126: another setup's effect (PsEffect) 1 after the input pass, 2 before it; 3 PsVig after it; 4 PsEffect
    // after it as a side pass (its output read by nothing); 0 none
    int effectAt = 0;
    // The resolve's and the brightness pass's constants as ranges of one larger buffer (ID3D11DeviceContext1), as Custom
    // Shaders Patch 0.3.2 binds them: other values at the buffer's start, which a replay without the ranges reads.
    bool cbRanges = false;
    ComPtr<ID3D11Buffer> ring;
    ComPtr<ID3D11DeviceContext1> c1;
    void bind_data(const float (&v)[4], int which) {
        ID3D11Buffer* b = g->cbData[which].Get();
        if (!cbRanges) {
            g->put(b, v, sizeof(v));
            g->c->PSSetConstantBuffers(10, 1, &b);
            return;
        }
        const UINT first = which ? 64 : 32, num = 16;
        std::vector<float> all(1024, 7.0f);
        std::memcpy(&all[first * 4], v, sizeof(v));
        g->put(ring.Get(), all.data(), 4096);
        b = ring.Get();
        c1->PSSetConstantBuffers1(10, 1, &b, &first, &num);
    }
    bool a2c = false;  // 0.9.17: the scene's planes drawn with alpha-to-coverage (a fence's state)
    ComPtr<ID3D11BlendState> a2cBlend;
    bool make() {
        ID3D11Device* d = g->d;
        if (cbRanges) {
            const D3D11_BUFFER_DESC rd = {
                4096, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            if (FAILED(g->c->QueryInterface(IID_PPV_ARGS(&c1))) || !c1 ||
                FAILED(d->CreateBuffer(&rd, nullptr, &ring)) || !ring)
                return false;
        }
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, res) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, bri) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_TYPELESS, 1, rs, yin) &&
                  g->texture(W / 2, H / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, glare[0]) &&
                  g->texture(W / 2, H / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, glare[1]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1, rs, tone) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1]) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, ext);
        for (int v = 0; v < 2 && swapImages; ++v)
            for (int i = 0; i < 3; ++i)
                ok = ok && g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, swap[v][i]);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        D3D11_RENDER_TARGET_VIEW_DESC yr = {};
        yr.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        yr.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC ys = {};
        ys.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ys.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        ys.Texture2D.MipLevels = 1;
        D3D11_RENDER_TARGET_VIEW_DESC tr = yr;
        tr.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        D3D11_SHADER_RESOURCE_VIEW_DESC ts = ys;
        ts.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ok = ok && SUCCEEDED(d->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
             SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
             SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
             SUCCEEDED(d->CreateRenderTargetView(res.Get(), nullptr, &resRtv)) &&
             SUCCEEDED(d->CreateShaderResourceView(res.Get(), nullptr, &resSrv)) &&
             SUCCEEDED(d->CreateRenderTargetView(bri.Get(), nullptr, &briRtv)) &&
             SUCCEEDED(d->CreateShaderResourceView(bri.Get(), nullptr, &briSrv)) &&
             SUCCEEDED(d->CreateRenderTargetView(yin.Get(), &yr, &yinRtv)) &&
             SUCCEEDED(d->CreateShaderResourceView(yin.Get(), &ys, &yinSrv)) &&
             SUCCEEDED(d->CreateRenderTargetView(glare[0].Get(), nullptr, &glareRtv[0])) &&
             SUCCEEDED(d->CreateShaderResourceView(glare[0].Get(), nullptr, &glareSrv[0])) &&
             SUCCEEDED(d->CreateRenderTargetView(glare[1].Get(), nullptr, &glareRtv[1])) &&
             SUCCEEDED(d->CreateShaderResourceView(glare[1].Get(), nullptr, &glareSrv[1])) &&
             SUCCEEDED(d->CreateRenderTargetView(tone.Get(), &tr, &toneRtv)) &&
             SUCCEEDED(d->CreateShaderResourceView(tone.Get(), &ts, &toneSrv)) &&
             SUCCEEDED(d->CreateRenderTargetView(finalTex[0].Get(), nullptr, &finalRtv[0])) &&
             SUCCEEDED(d->CreateRenderTargetView(finalTex[1].Get(), nullptr, &finalRtv[1])) &&
             SUCCEEDED(d->CreateRenderTargetView(ext.Get(), nullptr, &extRtv)) &&
             SUCCEEDED(d->CreateShaderResourceView(ext.Get(), nullptr, &extSrv));
        // YEBIS's full-screen triangle: positions (-1,-1), (-1,3), (3,-1), UV (0,1), (0,-1), (2,1); TEXCOORD0 and 1 the
        // eye UV, 2 the vignette's coordinates, 3 the 1x1's, 4 the eye pixel / 4 (the 4x4 dither, wrapped).
        const float pos[3][2] = {{-1, -1}, {-1, 3}, {3, -1}}, uv[3][2] = {{0, 1}, {0, -1}, {2, 1}};
        float v5[3][12] = {}, v4[3][10] = {};
        for (int i = 0; i < 3; ++i) {
            const float u = uv[i][0], v = uv[i][1];
            const float t[12] = {pos[i][0], pos[i][1], u, v, u, v, (u - 0.45f) * 0.9f, (v - 0.55f) * 0.75f, 0.5f, 0.5f,
                                 u * W / 4.0f, v * H / 4.0f};
            std::memcpy(v5[i], t, sizeof(t));
            const float t4[10] = {pos[i][0], pos[i][1], u, v, 0, 0, 0, 0, 0, 0};
            std::memcpy(v4[i], t4, sizeof(t4));
        }
        const uint16_t idx[3] = {0, 1, 2};
        const D3D11_BUFFER_DESC b5 = {sizeof(v5), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC b4 = {sizeof(v4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC bi = {sizeof(idx), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA d5 = {v5, 0, 0}, d4 = {v4, 0, 0}, di = {idx, 0, 0};
        return ok && SUCCEEDED(d->CreateBuffer(&b5, &d5, &vb5)) && SUCCEEDED(d->CreateBuffer(&b4, &d4, &vb4)) &&
               SUCCEEDED(d->CreateBuffer(&bi, &di, &ib));
    }
    void viewport(UINT w, UINT h) {
        const D3D11_VIEWPORT v = {0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        g->c->RSSetViewports(1, &v);
    }
    void target(ID3D11RenderTargetView* r, UINT w, UINT h) {
        g->c->OMSetRenderTargets(1, &r, nullptr);
        viewport(w, h);
    }
    // One eye: the scene with edges `edges`, then the post into finalTex[slot].
    void eye(const float (&edges)[4], int slot) {
        ID3D11DeviceContext* c = g->c;
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[4] = {};
        float cam[80];
        camera_for(edges, static_cast<float>(W), static_cast<float>(H), cam);
        ID3D11RenderTargetView* r = sceneRtv.Get();
        c->OMSetRenderTargets(1, &r, dsv.Get());
        viewport(W, H);
        c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        c->ClearRenderTargetView(sceneRtv.Get(), black);
        if (a2c) {
            if (!a2cBlend) {
                D3D11_BLEND_DESC bd = {};
                bd.AlphaToCoverageEnable = TRUE;
                bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                g->d->CreateBlendState(&bd, &a2cBlend);
            }
            c->OMSetBlendState(a2cBlend.Get(), nullptr, 0xffffffffu);
        }
        g->planes(cam, indirect);
        if (a2c) c->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        // The resolve (its weight in cbData at b10, a dynamic buffer the game maps for each draw), or ResolveSubresource.
        const float k[4] = {0.065f, 0, 0, 0}, bright[4] = {1.6f, 0, 0, 0};
        bind_data(k, 0);
        if (hwResolve)
            c->ResolveSubresource(res.Get(), 0, scene.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
        target(resRtv.Get(), W, H);
        c->IASetInputLayout(nullptr);
        c->VSSetShader(g->fullVs.Get(), nullptr, 0);
        if (!hwResolve) {
            c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
            c->PSSetShaderResources(0, 1, sceneSrv.GetAddressOf());
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 4, none);
        }
        // The brightness pass (its own cbData).
        bind_data(bright, 1);
        target(briRtv.Get(), W, H);
        c->PSSetShader(g->brightPs.Get(), nullptr, 0);
        c->PSSetShaderResources(0, 1, resSrv.GetAddressOf());
        ID3D11SamplerState* samplers[4] = {g->linClamp.Get(), g->linClamp.Get(), g->pointClamp.Get(), g->pointWrap.Get()};
        c->PSSetSamplers(0, 4, samplers);
        c->Draw(3, 0);
        c->PSSetShaderResources(0, 4, none);
        if (effectAt == 2)
            effect(briSrv.Get());
        // YEBIS's constants (one buffer, mapped again for each of its draws).
        const float yeb[36] = {1, 1, 1, 1,                                      // modulate
                               0.768f, 0.0286f, 0.0029f, 0, 0.0085f, 0.789f, 0.0029f, 0, 0.0085f, 0.0286f, 0.763f, 0,
                               1.537f, 0.0572f, 0.0058f, 0, 0.017f, 1.577f, 0.0058f, 0, 0.017f, 0.0572f, 1.526f, 0,
                               2.658f, 0.665f, 0.8333f, 0,                      // tonemap
                               0, 0, 1.0f / 255, -0.5f / 255};                  // misc: the dither
        g->put(g->yebis.Get(), yeb, sizeof(yeb));
        ID3D11Buffer* cb0 = g->yebis.Get();
        c->PSSetConstantBuffers(0, 1, &cb0);
        target(yinRtv.Get(), W, H);
        c->VSSetShader(g->uvFirstVs.Get(), nullptr, 0);
        c->PSSetShader(g->inputPs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* in2[2] = {resSrv.Get(), effectAt == 2 ? extSrv.Get() : briSrv.Get()};
        c->PSSetShaderResources(0, 2, in2);
        c->Draw(3, 0);
        c->PSSetShaderResources(0, 4, none);
        ID3D11ShaderResourceView* yinOut = yinSrv.Get();
        if (effectAt == 1 || effectAt == 3 || effectAt == 4) {
            effect(yinSrv.Get(), effectAt == 3);
            if (effectAt != 4)
                yinOut = extSrv.Get();
        }
        // The glare: a bright pass at half size, a blur across and down (its own buffer at b2).
        c->VSSetShader(g->fullVs.Get(), nullptr, 0);
        target(glareRtv[0].Get(), W / 2, H / 2);
        c->PSSetShader(g->downPs.Get(), nullptr, 0);
        c->PSSetShaderResources(0, 1, &yinOut);
        c->Draw(3, 0);
        c->PSSetShaderResources(0, 4, none);
        for (int pass = 0; pass < 2; ++pass) {
            const float dir[4] = {pass == 0 ? 1.0f : 0.0f, pass == 0 ? 0.0f : 1.0f, 0, 0};
            g->put(g->blur[pass].Get(), dir, sizeof(dir));
            ID3D11Buffer* b2 = g->blur[pass].Get();
            c->PSSetConstantBuffers(2, 1, &b2);
            target(glareRtv[1 - pass].Get(), W / 2, H / 2);
            c->PSSetShader(g->blurPs.Get(), nullptr, 0);
            c->PSSetShaderResources(0, 1, glareSrv[pass].GetAddressOf());
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 4, none);
        }
        // The tone pass: drawn indexed from its vertex buffer (glare[0] holds the blurred glare).
        g->put(g->yebis.Get(), yeb, sizeof(yeb));
        target(toneRtv.Get(), W, H);
        const UINT stride5 = 48, stride4 = 40, offset = 0;
        c->IASetInputLayout(g->layout5.Get());
        c->IASetVertexBuffers(0, 1, vb5.GetAddressOf(), &stride5, &offset);
        c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        c->VSSetShader(g->vb5Vs.Get(), nullptr, 0);
        c->PSSetShader(g->tonePs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* in4[4] = {yinOut, glareSrv[0].Get(), g->exposureSrv.Get(), g->ditherSrv.Get()};
        c->PSSetShaderResources(0, 4, in4);
        c->DrawIndexed(3, 0, 0);
        c->PSSetShaderResources(0, 4, none);
        // The final: the fade.
        g->put(g->yebis.Get(), yeb, sizeof(yeb));
        target(finalRtv[slot].Get(), W, H);
        c->IASetInputLayout(g->layout4.Get());
        c->IASetVertexBuffers(0, 1, vb4.GetAddressOf(), &stride4, &offset);
        c->VSSetShader(g->vb4Vs.Get(), nullptr, 0);
        c->PSSetShader(g->finalPs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* in3[3] = {toneSrv.Get(), g->fadeColourSrv.Get(), g->fadeAlphaSrv.Get()};
        c->PSSetShaderResources(0, 3, in3);
        c->Draw(3, 0);
        c->PSSetShaderResources(0, 4, none);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        c->IASetInputLayout(nullptr);
        ID3D11Buffer* noVb = nullptr;
        c->IASetVertexBuffers(0, 1, &noVb, &stride5, &offset);
    }
    // The effect from `in` into ext (a full-screen pass of the eye's size, SV_Position then TEXCOORD0).
    void effect(ID3D11ShaderResourceView* in, bool vignette = false) {
        ID3D11DeviceContext* c = g->c;
        ID3D11ShaderResourceView* none[4] = {};
        target(extRtv.Get(), W, H);
        c->VSSetShader(vignette ? g->uvFirstVs.Get() : g->fullVs.Get(), nullptr, 0);
        c->PSSetShader(vignette ? g->vigPs.Get() : g->effectPs.Get(), nullptr, 0);
        c->PSSetShaderResources(0, 1, &in);
        c->Draw(3, 0);
        c->PSSetShaderResources(0, 4, none);
    }
    int image() const { return frames % 3; }
    void frame() {
        for (int e = 0; e < 2; ++e) {
            eye(kEye[viewOf[e]], e);
            g->c->CopyResource(swap[viewOf[e]][image()].Get(), finalTex[e].Get());  // OpenComposite's submit
        }
        ++frames;
    }
};

std::string log_text() { return read_text(simqvfr::log_file()); }

// 8-bit RGBA pixels (the atlas's focus picture, the reference's crop): the largest channel difference's mean, 99th
// percentile and largest.
void diff(const std::vector<uint8_t>& a, size_t aw, size_t ax, size_t ay, const std::vector<uint8_t>& b, size_t bw, size_t bx,
          size_t by, size_t w, size_t h, double& mean, double& p99, int& worst) {
    std::vector<int> d;
    d.reserve(w * h);
    for (size_t y = 0; y < h; ++y)
        for (size_t x = 0; x < w; ++x) {
            const uint8_t* p = &a[((ay + y) * aw + ax + x) * 4];
            const uint8_t* q = &b[((by + y) * bw + bx + x) * 4];
            d.push_back(std::max({std::abs(p[0] - q[0]), std::abs(p[1] - q[1]), std::abs(p[2] - q[2])}));
        }
    double s = 0;
    for (int v : d)
        s += v;
    mean = d.empty() ? 0 : s / static_cast<double>(d.size());
    std::sort(d.begin(), d.end());
    p99 = d.empty() ? 0 : d[std::min(d.size() - 1, d.size() * 99 / 100)];
    worst = d.empty() ? 0 : d.back();
}

// W3's measure (mod_w3_logic.h) on the atlas: A the eye's final (cell 0 at 0,0), B the focus picture (at 0, ch) over
// the focus rectangle (Fx, Fy, Fw, Fh on the eye), 4x4-pixel cells with a 16-pixel margin.
acmod::W3Measure seam(const std::vector<uint8_t>& atlas, size_t aw, size_t ch, size_t fw, size_t fh, float Fx, float Fy,
                      float Fw, float Fh, size_t W, size_t H) {
    const int L = static_cast<int>(acmod::kW3Cell), M = 16;
    const int rx = static_cast<int>(std::floor(Fx)) - M, ry = static_cast<int>(std::floor(Fy)) - M;
    const int gw = (static_cast<int>(std::ceil(Fw)) + 2 * M + 1) / L, gh = (static_cast<int>(std::ceil(Fh)) + 2 * M + 1) / L;
    std::vector<acmod::W3Cell> cells(static_cast<size_t>(gw) * gh);
    const auto px = [&](size_t x, size_t y, int c) { return atlas[(y * aw + x) * 4 + c] / 255.0f; };
    const auto bilinear = [&](float x, float y, int c) {  // the focus picture at its texel coordinates (clamped)
        x = std::clamp(x - 0.5f, 0.0f, static_cast<float>(fw - 1));
        y = std::clamp(y - 0.5f, 0.0f, static_cast<float>(fh - 1));
        const size_t x0 = static_cast<size_t>(x), y0 = static_cast<size_t>(y);
        const size_t x1 = std::min(x0 + 1, fw - 1), y1 = std::min(y0 + 1, fh - 1);
        const float fx = x - x0, fy = y - y0;
        const float a = px(x0, ch + y0, c) * (1 - fx) + px(x1, ch + y0, c) * fx;
        const float b = px(x0, ch + y1, c) * (1 - fx) + px(x1, ch + y1, c) * fx;
        return a * (1 - fy) + b * fy;
    };
    for (int j = 0; j < gh; ++j)
        for (int i = 0; i < gw; ++i) {
            acmod::W3Cell& cell = cells[static_cast<size_t>(j) * gw + i];
            const int x0 = rx + i * L, y0 = ry + j * L;
            const bool av = x0 >= 0 && y0 >= 0 && x0 + L <= static_cast<int>(W) && y0 + L <= static_cast<int>(H);
            for (int c = 0; c < 3; ++c) {
                float a = 0, b = 0;
                for (int y = 0; y < L && av; ++y)
                    for (int x = 0; x < L; ++x)
                        a += px(static_cast<size_t>(x0 + x), static_cast<size_t>(y0 + y), c);
                cell.a[c] = a / (L * L);
                const bool bv = x0 >= Fx - 1e-3f && y0 >= Fy - 1e-3f && x0 + L <= Fx + Fw + 1e-3f && y0 + L <= Fy + Fh + 1e-3f;
                for (int y = 0; y < 4 && bv; ++y)
                    for (int x = 0; x < 4; ++x) {
                        const float ex = x0 + (x + 0.5f) / 4 * L, ey = y0 + (y + 0.5f) / 4 * L;
                        b += bilinear((ex - Fx) / Fw * fw, (ey - Fy) / Fh * fh, c);
                    }
                cell.b[c] = b / 16;
                cell.bv = bv ? 1.0f : 0.0f;
            }
            cell.av = av ? 1.0f : 0.0f;
        }
    return acmod::w3_measure(cells.data(), static_cast<uint32_t>(gw), static_cast<uint32_t>(gh), true);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"simqvfr-ac-w4-warp-test.ini");
    DeleteFileW(ini.c_str());
    const size_t logStart = log_text().size();
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/')
            ch = L'\\';
    const UINT W = 400, H = 320;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    // (the device after the mod: the service sees the game's shaders made, their identities, the resolve's twin)
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w2_ab", L"0", ini.c_str());
    // 0.9.0: sessions 1-5 without W5 (now on by default; sessions 6 and 7 set it), the self-checks on.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"0", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_checks", L"1", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w3_room_mb", L"64", ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_probe_at", L"none", ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    std::string why;
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!a)
        return test_result();
    // The service goes in at instance_created; the game's device and shaders after it (their identities, the resolve's
    // pixel-position twin).
    a->instance_created(ini.c_str(), L"views4");
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &context)),
          "a WARP device");
    if (!device)
        return test_result();
    Gpu gpu;
    gpu.d = device.Get();
    gpu.c = context.Get();
    check(gpu.make(), "the game's shaders");
    const std::wstring roles = L"resolve=" + std::wstring(gpu.names[0].begin(), gpu.names[0].end()) +
                               L",brightness=" + std::wstring(gpu.names[1].begin(), gpu.names[1].end()) +
                               L",input=" + std::wstring(gpu.names[2].begin(), gpu.names[2].end()) +
                               L",tone=" + std::wstring(gpu.names[3].begin(), gpu.names[3].end()) +
                               L",final=" + std::wstring(gpu.names[4].begin(), gpu.names[4].end());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", roles.c_str(), ini.c_str());
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.focusFraction = 0.35;
    start.focusFractionY = 0.35;
    start.ini = ini.c_str();
    check(a->qvfr_start(start), "QVFR started (W4)");
    const SqvfrHost& host = simqvfr::mod_api::host_table();

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    for (int v = 0; v < 2; ++v) {
        views[v].pose.orientation.w = 1;
        views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
    }
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    // View 0's box: 0.35 of its tangents (140x112 eye pixels) at eye pixels 130,100: the focus picture 280x224 is the
    // eye at exactly twice its density there, so the reference (the eye drawn at 800x640) crops it pixel for pixel.
    const float hw = 2.1f * 0.35f / 2, hh = 2.1f * 0.35f / 2;
    const float gaze[2][2] = {{-1.2f + 130.0f / 400 * 2.1f + hw, 1.0f - 100.0f / 320 * 2.1f - hh}, {0.0f, -0.05f}};
    const bool valid[2] = {true, true};
    const float Fx = 130, Fy = 100, Fw = 140, Fh = 112;
    const UINT FW = 280, FH = 224;
    ID3D11Texture2D* atlas = nullptr;
    int composed = 0, refused = 0;
    const auto run = [&](Game& gm, int frames) {
        for (int f = 0; f < frames; ++f) {
            a->qvfr_note_views(views, 2);
            a->qvfr_set_gaze(gaze, valid, true);
            gm.frame();
            a->frame_end();
            host.d3d11_hooks_bypass(1);
            simqvfr::Views4Frame r{};
            a->qvfr_take_frame(r);
            ID3D11Texture2D* const eyes[2] = {gm.swap[0][(gm.frames - 1) % 3].Get(), gm.swap[1][(gm.frames - 1) % 3].Get()};
            float u[4][4] = {};
            ID3D11Texture2D* t = a->qvfr_views_atlas_rects(eyes, rects, u);
            host.d3d11_hooks_bypass(0);
            if (t) {
                ++composed;
                atlas = t;
            } else {
                ++refused;
            }
        }
    };
    const auto session = [&](Game& gm) {
        a->views_offered(W, H);
        a->d3d11_session(device.Get());
        gm.g = &gpu;
        gm.W = W;
        gm.H = H;
        return gm.make();
    };

    // The reference: the whole eye (view 0) at twice the size, the same chain, cropped where the focus box is.
    std::vector<uint8_t> ref;
    UINT rw = 0, rh = 0;
    {
        Game rgame;
        rgame.g = &gpu;
        rgame.W = 2 * W;
        rgame.H = 2 * H;
        rgame.swapImages = false;
        host.d3d11_hooks_bypass(1);
        check(rgame.make(), "the reference's targets (800x640)");
        rgame.eye(kEye[0], 0);
        ref = gpu.read(rgame.finalTex[0].Get(), 4, rw, rh);
        host.d3d11_hooks_bypass(0);
        check(rw == 2 * W && rh == 2 * H && ref.size() == static_cast<size_t>(rw) * rh * 4, "the reference read back");
    }
    char what[700];

    // 1. W4: 640 frames (the verdict at 600 scene frames).
    Game game;
    check(session(game), "the game's targets (made after the rule was armed)");
    check(host.d3d11_hooks_installed() == 1, "the session's hooks in");
    run(game, 640);
    std::snprintf(what, sizeof(what), "W4: 640 frames: %d composed, %d not (the eye order learned)", composed, refused);
    check(composed >= 635, what);
    UINT aw = 0, ah = 0;
    std::vector<uint8_t> atlasPx;
    host.d3d11_hooks_bypass(1);
    if (atlas)
        atlasPx = gpu.read(atlas, 4, aw, ah);
    host.d3d11_hooks_bypass(0);
    double w4Mean = 99, w4P99 = 99;
    int w4Worst = 255;
    acmod::W3Measure w4Seam;
    // (0.9.1: the atlas's cell held at the room's largest focus view, at least the eye: the focus pictures at (0, ah / 2))
    if (aw >= 2 * W && ah >= 2 * H && ref.size() == static_cast<size_t>(rw) * rh * 4) {
        diff(atlasPx, aw, 0, ah / 2, ref, rw, static_cast<size_t>(2 * Fx), static_cast<size_t>(2 * Fy), FW, FH, w4Mean, w4P99,
             w4Worst);
        w4Seam = seam(atlasPx, aw, ah / 2, FW, FH, Fx, Fy, Fw, Fh, W, H);
    }
    // (the dither alone: each focus pixel takes the eye's dither cell where the reference has its own; measured with the
    // dither off: mean 0.39, p99 2, worst 4; the rest the glare from the eye's content and the scene's MSAA edges)
    std::snprintf(what, sizeof(what), "W4: the focus picture against the chain run on a true focus-density render: mean %.3f, "
                                      "99th percentile %.1f, worst %d 8-bit steps (within mean 0.8, p99 3, worst 6)",
                  w4Mean, w4P99, w4Worst);
    check(w4Mean <= 0.8 && w4P99 <= 3 && w4Worst <= 6, what);
    std::string wh;
    const bool seamOk = acmod::w3_measure_pass(true, w4Seam, &wh);
    std::snprintf(what, sizeof(what), "W4: W3's measure on the atlas (the judge's rule): %s -> %s",
                  acmod::w3_measure_text(true, w4Seam).c_str(), seamOk ? "PASS" : wh.c_str());
    check(seamOk, what);
    std::printf("%s\n", what);
    const size_t logW4 = log_text().size();
    a->session_destroyed();
    const std::string log1 = log_text().substr(logStart, log_text().size() - logStart);
    const auto has = [&](const std::string& log, const char* s) { return log.find(s) != std::string::npos; };
    check(has(log1, "ac: W4: ac_w4 1, ac_w4_structure 1, ac_w4_shaders resolve="), "W4's settings line");
    check(has(log1, "W4 on (ac_w4 1, session "), "W4 on");
    check(has(log1, "W4 chain (session ") && has(log1, "resolve ") && has(log1, " -> brightness ") &&
              has(log1, " -> input ") && has(log1, " -> tone ") && has(log1, " -> final "),
          "the chain recognised, in order, each pass reading the one before's output");
    {
        const size_t at = log1.find("the post not replayed");
        if (at != std::string::npos)
            std::printf("%s\n", log1.substr(log1.rfind('\n', at) + 1, log1.find('\n', at) - log1.rfind('\n', at) - 1).c_str());
        check(at == std::string::npos, "no fall-back in the known chain (past the session's first frames)");
    }
    {
        size_t at = 0, n = 0, pass = 0;
        while ((at = log1.find("W4 replay check (frame ", at)) != std::string::npos) {
            const size_t end = log1.find('\n', at);
            const std::string line = log1.substr(at, end - at);
            ++n;
            pass += line.find("-> PASS") != std::string::npos ? 1 : 0;
            if (n == 1)
                std::printf("%s\n", line.c_str());
            at = end;
        }
        std::snprintf(what, sizeof(what), "the replay checks: %zu of %zu PASS (the game's post replayed on the eye's own "
                                          "scene reproduces its final)", pass, n);
        check(n >= 4 && pass == n, what);
    }
    check(has(log1, "W3 compare (frame ") && !has(log1, ") -> FAIL ("), "W3's compares (the judge) PASS");
    check(has(log1, "W4 split (frame "), "the split lines");
    check(has(log1, "W4: the focus picture by the game's own post replayed on the focus view (") &&
              has(log1, "-> PASS (the focus picture is the game's own post"),
          "the W4 verdict PASS");
    {
        const size_t at = log1.find("W4: the focus picture by the game's own post");
        std::printf("%s\n", at == std::string::npos ? "(no W4 verdict)" : log1.substr(at, log1.find('\n', at) - at).c_str());
        const size_t sp = log1.find("W4 split (frame ");
        if (sp != std::string::npos)
            std::printf("%s\n", log1.substr(sp, log1.find('\n', sp) - sp).c_str());
    }
    check(!has(log1, "an exception in"), "no exception in any observer");
    (void)logW4;

    // 2. A chain the mod doesn't know (the tone pass's identity wrong) with the structure off (0.7.0's way): said, W3's
    // transfer composed.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", (roles.substr(0, roles.find(L",tone=")) +
                                                             L",tone=0123456789abcdef" + roles.substr(roles.find(L",final=")))
                                                                .c_str(),
                               ini.c_str());
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_structure", L"0", ini.c_str());
    const size_t log2Start = log_text().size();
    Game game2;
    composed = refused = 0;
    check(session(game2), "session 2's targets");
    run(game2, 30);
    a->session_destroyed();
    const std::string log2 = log_text().substr(log2Start);
    check(composed >= 28, "session 2 composed (by W3's transfer)");
    check(has(log2, "the post not replayed: no tone pass seen; W3's transfer for this view"),
          "an unknown chain (ac_w4_structure 0): the fall-back said");
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_structure", nullptr, ini.c_str());

    // 3. ac_w4=0: W3's transfer as before; its error against the same reference.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4", L"0", ini.c_str());
    const size_t log3Start = log_text().size();
    Game game3;
    composed = refused = 0;
    check(session(game3), "session 3's targets");
    run(game3, 60);
    host.d3d11_hooks_bypass(1);
    std::vector<uint8_t> atlas3 = atlas ? gpu.read(atlas, 4, aw, ah) : std::vector<uint8_t>();
    host.d3d11_hooks_bypass(0);
    a->session_destroyed();
    const std::string log3 = log_text().substr(log3Start);
    double tMean = 0, tP99 = 0;
    int tWorst = 0;
    acmod::W3Measure tSeam;
    if (aw >= 2 * W && ah >= 2 * H && atlas3.size() == static_cast<size_t>(aw) * ah * 4) {
        diff(atlas3, aw, 0, ah / 2, ref, rw, static_cast<size_t>(2 * Fx), static_cast<size_t>(2 * Fy), FW, FH, tMean, tP99,
             tWorst);
        tSeam = seam(atlas3, aw, ah / 2, FW, FH, Fx, Fy, Fw, Fh, W, H);
    }
    std::snprintf(what, sizeof(what), "ac_w4=0 (W3's transfer): against the same reference mean %.3f, p99 %.1f, worst %d; "
                                      "W3's measure %s (W4's: mean %.3f, p99 %.1f, rim %.2f)",
                  tMean, tP99, tWorst, acmod::w3_measure_text(true, tSeam).c_str(), w4Mean, w4P99, w4Seam.rimDiff);
    std::printf("%s\n", what);
    check(composed >= 55 && tMean > w4Mean, what);
    check(!has(log3, "W4 "), "ac_w4=0: no W4 line");
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4", L"1", ini.c_str());
    const auto line_of = [&](const std::string& log, const char* s) {
        const size_t at = log.find(s);
        return at == std::string::npos ? std::string("(none)") : log.substr(at, log.find('\n', at) - at);
    };
    // 0.9.14: the first pass check of a session (one eye's): each pass's name and mean, in the chain's order; the first
    // one over 0.5 8-bit steps ("none": every pass the game's).
    struct PassCheck {
        std::string names, first = "none";
        int count = 0;
    };
    const auto pass_checks = [&](const std::string& log) {
        PassCheck pc;
        const size_t q = log.find("W4 pass checks queued (session");
        const size_t frameAt = q == std::string::npos ? q : log.find(", frame ", q);
        const size_t eyeAt = q == std::string::npos ? q : log.find(", eye ", q);
        if (frameAt == std::string::npos || eyeAt == std::string::npos) return pc;
        // (that check's lines: its frame, its eye; read back in any order, put in the chain's)
        const std::string frame = log.substr(frameAt, log.find(',', frameAt + 1) - frameAt + 1);
        const std::string eye = ", the game's eye " + log.substr(eyeAt + 6, 1);
        std::string role[9];
        double mean[9] = {};
        bool seen[9] = {};
        for (size_t at = log.find("W4 pass check (session", q); at != std::string::npos;
             at = log.find("W4 pass check (session", at + 1)) {
            const std::string l = log.substr(at, log.find('\n', at) - at);
            const size_t n0 = l.find("): "), n1 = l.find(" (pixel shader"), m0 = l.find(": mean "),
                         p0 = l.find("; pass ");
            if (l.find(eye) == std::string::npos || l.find(frame) == std::string::npos || n0 == std::string::npos ||
                n1 == std::string::npos || m0 == std::string::npos || p0 == std::string::npos)
                continue;
            const int index = std::atoi(l.c_str() + p0 + 7);
            if (index < 1 || index > 9) continue;
            role[index - 1] = l.substr(n0 + 3, l.rfind(' ', n1 - 1) - (n0 + 3));  // ("extra 1": two words)
            mean[index - 1] = std::atof(l.c_str() + m0 + 7);
            seen[index - 1] = true;
        }
        for (int i = 0; i < 9; ++i) {
            if (!seen[i]) continue;
            char num[32];
            std::snprintf(num, sizeof(num), "=%.2f", mean[i]);
            pc.names += (pc.names.empty() ? "" : " ") + role[i] + num;
            if (pc.first == "none" && mean[i] > 0.5) pc.first = role[i];
            ++pc.count;
        }
        return pc;
    };

    // 4. (0.8.0) No shader named: the real game's hashes (none of them WARP's): every pass by its structure; W3's transfer
    // until the first replay check (scene frame 75) proves the chain, then the replay.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", nullptr, ini.c_str());
    const size_t log4Start = log_text().size();
    Game game4;
    composed = refused = 0;
    check(session(game4), "session 4's targets");
    run(game4, 160);
    a->session_destroyed();
    const std::string log4 = log_text().substr(log4Start);
    std::printf("%s\n%s\n", line_of(log4, "W4 chain (session").c_str(), line_of(log4, "found by structure PROVEN").c_str());
    check(has(log4, "a pass found by STRUCTURE: shown once a replay check") && has(log4, " by structure (input t"),
          "no shader known: the chain recognised by structure");
    check(has(log4, " x \"a chain found by structure, not proven by a replay check yet\""),
          "W3's transfer until it is proven (the reason counted)");
    check(has(log4, "found by structure PROVEN by its replay check"), "the replay check proves it");
    {
        const std::string v = line_of(log4, "W4: the focus picture by the game's own post replayed on the focus view (");
        std::printf("%s\n", v.c_str());
        const size_t at = v.find(" from a chain found by structure");
        const size_t n = at == std::string::npos ? 0 : std::strtoull(v.c_str() + v.rfind(", ", at) + 2, nullptr, 10);
        std::snprintf(what, sizeof(what), "replayed from the proven structural chain after it: %zu focus pictures", n);
        check(n >= 100, what);
    }

    // 5. (0.8.0) The resolve by the game's ResolveSubresource (the known shaders for the rest): replayed with W4's box
    // average, the replay checks exact.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", roles.c_str(), ini.c_str());
    const size_t log5Start = log_text().size();
    Game game5;
    game5.hwResolve = true;
    composed = refused = 0;
    check(session(game5), "session 5's targets");
    run(game5, 160);
    a->session_destroyed();
    const std::string log5 = log_text().substr(log5Start);
    std::printf("%s\n%s\n", line_of(log5, "W4 chain (session").c_str(), line_of(log5, "W4 replay check (frame").c_str());
    check(has(log5, "resolve the game's ResolveSubresource (input t4) -> brightness "), "the hardware resolve in the chain");
    check(has(log5, "W4 replay check (frame ") && !has(log5, "-> FAIL ("), "its replay checks and W3's compares PASS");
    check(!has(log5, "the post not replayed: no resolve pass seen"), "no 'no resolve pass seen' any more");
    {
        const std::string v = line_of(log5, "W4: the focus picture by the game's own post replayed on the focus view (");
        std::printf("%s\n", v.c_str());
        const size_t at = v.find(" with the game's ResolveSubresource as the resolve");
        const size_t n = at == std::string::npos ? 0 : std::strtoull(v.c_str() + v.rfind("; ", at) + 2, nullptr, 10);
        std::snprintf(what, sizeof(what), "focus pictures replayed with the hardware resolve: %zu", n);
        check(n >= 250, what);
    }

    // 6. W5 (ac_w5=1): a scene plane inside the focus box drawn by DrawInstancedIndirect (instancing on WARP can't double
    // it): redrawn for the focus view; W3's compares PASS; the W5 verdict PASS.
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"1", ini.c_str());
    const size_t log6Start = log_text().size();
    Game game6;
    game6.indirect = true;
    composed = refused = 0;
    check(session(game6), "session 6's targets");
    run(game6, 160);
    a->session_destroyed();
    const std::string log6 = log_text().substr(log6Start);
    std::printf("%s\n%s\n%s\n", line_of(log6, "W5 on (ac_w5 1").c_str(), line_of(log6, "the first redrawn draw").c_str(),
                line_of(log6, "W5: ").c_str());
    check(has(log6, "W5 on (ac_w5 1, session ") && has(log6, "the backend instancing because"), "W5 on, its backend said");
    check(has(log6, "the first redrawn draw: eye ") && has(log6, "DrawInstancedIndirect"), "the indirect draw redrawn");
    check(has(log6, "W3 compare (frame ") && !has(log6, "-> FAIL ("), "W3's compares PASS with the indirect plane");
    check(has(log6, "W5: instancing (") && has(log6, "; scene draws by kind: ") &&
              has(log6, "DrawInstancedIndirect ") && has(log6, "-> PASS (every scene draw reaches the focus view"),
          "the W5 verdict PASS, the indirect draw counted redrawn");

    // 7. ac_w5=0: the same plane missing from the focus view: W3's scene compare FAILS (a hole is caught).
    WritePrivateProfileStringW(L"mod_ac", L"ac_w5", L"0", ini.c_str());
    const size_t log7Start = log_text().size();
    Game game7;
    game7.indirect = true;
    composed = refused = 0;
    check(session(game7), "session 7's targets");
    run(game7, 160);
    a->session_destroyed();
    const std::string log7 = log_text().substr(log7Start);
    std::printf("%s\n", line_of(log7, "the room vs the eye's scene colour, tone mapped").c_str());
    check(has(log7, "the room vs the eye's scene colour, tone mapped): ") && has(log7, "-> FAIL ("),
          "ac_w5=0: the indirect plane missing from the focus view: W3's scene compare FAILS");
    check(!has(log7, "W5 "), "ac_w5=0: no W5 line");
    check(!has(log4 + log5 + log6 + log7, "an exception in"), "no exception in any observer (sessions 4-7)");

    // 8. (0.9.0) A CLEAN [mod_ac] (no key at all: the shipped defaults, as a player's launch): W2..W5 on, no self-check;
    // the WARP chain's shaders aren't the game's, so its passes are found by structure and proven by the replay check
    // alone (the one check a player's launch runs, and only until a chain found by structure is proven); then the focus
    // picture by the replay, against the same reference as session 1; no compare, no summary, no verdict; the health line.
    WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
    const size_t log8Start = log_text().size();
    Game game8;
    composed = refused = 0;
    check(session(game8), "session 8's targets (a clean [mod_ac])");
    run(game8, 200);
    host.d3d11_hooks_bypass(1);
    std::vector<uint8_t> atlas8 = atlas ? gpu.read(atlas, 4, aw, ah) : std::vector<uint8_t>();
    host.d3d11_hooks_bypass(0);
    a->session_destroyed();
    const std::string log8 = log_text().substr(log8Start);
    double cMean = 99, cP99 = 99;
    int cWorst = 255;
    if (aw >= 2 * W && ah >= 2 * H && atlas8.size() == static_cast<size_t>(aw) * ah * 4)
        diff(atlas8, aw, 0, ah / 2, ref, rw, static_cast<size_t>(2 * Fx), static_cast<size_t>(2 * Fy), FW, FH, cMean, cP99,
             cWorst);
    std::snprintf(what, sizeof(what), "a clean ini: %d of 200 frames composed; the focus picture against the reference mean "
                                      "%.3f, p99 %.1f, worst %d (session 1's bounds)",
                  composed, cMean, cP99, cWorst);
    std::printf("%s\n%s\n", what, line_of(log8, "health (session").c_str());
    check(composed >= 195 && cMean <= 0.8 && cP99 <= 3 && cWorst <= 6, what);
    check(has(log8, "W5 on (ac_w5 1, session ") && has(log8, "W4 chain (session ") &&
              has(log8, "found by structure PROVEN by its replay check"),
          "a clean ini: W4 and W5 on by default, the chain proven by its replay check");
    {
        size_t at = 0, checks = 0;
        while ((at = log8.find("W4 replay check (frame ", at)) != std::string::npos) {
            ++checks;
            ++at;
        }
        std::snprintf(what, sizeof(what), "a clean ini: %zu replay checks (the proof only: one a view every 30 frames until "
                                          "it comes back, none after)", checks);
        check(checks >= 1 && checks <= 8, what);
    }
    check(!has(log8, "W3 compare (frame ") && !has(log8, "compare ac W") && !has(log8, "W2 compare queued") &&
              !has(log8, "W4 split (") && !has(log8, "summary frame ") && !has(log8, "self-check (") &&
              !has(log8, "self-check result") &&
              !has(log8, "-> PASS (") && !has(log8, "-> CHECK ("),
          "a clean ini: no self-check's compare, no summary, no verdict (ac_checks 0)");
    check(has(log8, "ac mvr: health (session ") && has(log8, "QVFR on; widened yes") &&
              has(log8, "[at the session's end]"),
          "a clean ini: the health line (at the session's end; also every 600 frames and at scene frame 600)");
    check(!has(log8, "an exception in") && !has(log8, "QVFR given up"), "a clean ini: no exception, nothing given up");

    // 9-10. (issue 126) Another setup's extra per-pixel effect in the post, a clean [mod_ac]: 9 between YEBIS's input
    // pass and the tone pass (an extra pass); 10 between the brightness and the input pass, YEBIS's input known by its
    // shader (the reporter's chain: the effect takes the input's place, the known input copy is the extra pass). Each
    // chain found by structure, proven by its replay check (the effect replayed in order), then shown.
    for (int variant = 1; variant <= 2; ++variant) {
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        if (variant == 2) {
            const std::wstring input = L"input=" + std::wstring(gpu.names[2].begin(), gpu.names[2].end());
            WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", input.c_str(), ini.c_str());
        }
        const size_t logStartX = log_text().size();
        Game gx;
        gx.effectAt = variant;
        composed = refused = 0;
        check(session(gx), "the extra effect's session: its targets");
        run(gx, 200);
        a->session_destroyed();
        const std::string logx = log_text().substr(logStartX);
        const std::string chain = line_of(logx, "W4 chain (session");
        const std::string proven = line_of(logx, "found by structure PROVEN");
        std::printf("%s\n%s\n%s\n", chain.c_str(), proven.c_str(), line_of(logx, "W4 replay check (frame").c_str());
        const char* name = variant == 1 ? "an effect after the input pass" : "an effect before the known input pass";
        std::snprintf(what, sizeof(what), "%s: the chain with one extra pass (%s layout), by structure", name,
                      variant == 1 ? "its SV_Position+TEXCOORD0" : "YEBIS's input copy's TEXCOORD0..+SV_Position");
        check(chain.find(" -> extra ") != std::string::npos &&
                  chain.find(variant == 1 ? "(input t0, SV_Position+TEXCOORD0 layout) -> tone "
                                          : "by structure (input t1, TEXCOORD0..+SV_Position layout) -> tone ") !=
                      std::string::npos &&
                  chain.find("a pass found by STRUCTURE") != std::string::npos,
              what);
        std::snprintf(what, sizeof(what), "%s: the replay check proves it (no FAIL), %d of 200 frames composed", name,
                      composed);
        check(!proven.empty() && proven != "(none)" && !has(logx, "-> FAIL (") && composed >= 195, what);
        // 0.9.14: the input pass's layout in the chain line; variant 2's input is the effect, drawn with the resolve's
        // and the brightness pass's vertex shader: their layout.
        std::snprintf(what, sizeof(what), "%s: the input pass's layout said (%s)", name,
                      variant == 2 ? "the effect's: the resolve's vertex shader" : "YEBIS's input copy's: the role's");
        check(chain.find(variant == 2 ? ", SV_Position+TEXCOORD0 layout) -> extra "
                                      : ", TEXCOORD0..+SV_Position layout) -> extra ") != std::string::npos,
              what);
        // The pass check's control: on the check that proves the chain every pass matches the game's.
        const PassCheck pc = pass_checks(logx);
        std::snprintf(what, sizeof(what),
                      "ac_w4 gate pass-check control (%s): passes=%d %s first_divergent=%s -> FAIL "
                      "as it must",
                      name, pc.count, pc.names.c_str(), pc.first.c_str());
        check(pc.count >= 5 && pc.first == "none", what);
        const std::string health = line_of(logx, "ac mvr: health (session ");
        std::printf("%s\n", health.c_str());
        check(!has(logx, "a third per-pixel pass") && !has(logx, "an exception in"),
              "the extra effect: no near miss, no exception");
    }
    // 11. A vignette by its own UV in an extra pass (W4 replays extra passes with the focus picture's UV): the replay
    // check FAILS the chain (0.9.14: checked again 300 frames later, refused after 5 failures: mod_w4_logic.h W4Proof);
    // W3's transfer meanwhile, nothing composed wrongly.
    {
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        const size_t logStartX = log_text().size();
        Game gx;
        gx.effectAt = 3;
        composed = refused = 0;
        check(session(gx), "the vignette effect's session: its targets");
        run(gx, 200);
        a->session_destroyed();
        const std::string logx = log_text().substr(logStartX);
        const std::string chain = line_of(logx, "W4 chain (session");
        const std::string verdict = line_of(logx, "failed its replay check 1 of 5");
        std::printf("%s\n%s\n%s\n", chain.c_str(), verdict.c_str(), line_of(logx, "W4 replay check (frame").c_str());
        check(chain.find(" -> extra ") != std::string::npos && verdict != "(none)" &&
                  verdict.find("checked again from frame ") != std::string::npos &&
                  !has(logx, "found by structure PROVEN") && !has(logx, "found by structure REFUSED") &&
                  has(logx, "a chain found by structure that failed its replay check, checked again later") &&
                  composed >= 195,
              "a vignette in an extra pass: its replay check FAILS the chain (1 of 5, checked again later), W3's "
              "transfer composed");
        // 0.9.14: the pass check names the pass that diverges first: the vignette's extra pass (the passes before it
        // match the game's; the tone pass and the final inherit it).
        const PassCheck pc = pass_checks(logx);
        std::printf("%s\n", line_of(logx, "W4 pass checks queued (session").c_str());
        std::snprintf(what, sizeof(what), "ac_w4 gate pass-check: passes=%d %s first_divergent=%s", pc.count,
                      pc.names.c_str(), pc.first.c_str());
        check(pc.count >= 5 && pc.first == "extra 1", what);
    }
    // 12. A side pass after the input (its output read by nothing in the chain), the known shaders named: the chain
    // exactly session 1's (known, shown at once, the same signature), no extra pass.
    {
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", roles.c_str(), ini.c_str());
        const size_t logStartX = log_text().size();
        Game gx;
        gx.effectAt = 4;
        composed = refused = 0;
        check(session(gx), "the side pass's session: its targets");
        run(gx, 160);
        a->session_destroyed();
        const std::string logx = log_text().substr(logStartX);
        const auto sig_of = [&](const std::string& log) {
            const std::string l = line_of(log, "W4 chain (session");
            const size_t at = l.find(", eye ");
            return at == std::string::npos ? std::string() : l.substr(at + 9, 16);
        };
        const std::string chain = line_of(logx, "W4 chain (session");
        std::printf("%s\n(session 1's: %s)\n", chain.c_str(), line_of(log1, "W4 chain (session").c_str());
        std::snprintf(what, sizeof(what), "a side pass: the known chain shown at once, no extra pass, signature %s = "
                                          "session 1's %s; %d of 160 composed",
                      sig_of(logx).c_str(), sig_of(log1).c_str(), composed);
        check(chain.find("shown at once (known shaders)") != std::string::npos &&
                  chain.find(" -> extra ") == std::string::npos && !sig_of(logx).empty() &&
                  sig_of(logx) == sig_of(log1) && !has(logx, "the post not replayed: the tone") && composed >= 155,
              what);
    }
    // 12b. The resolve's and the brightness pass's constants bound as ranges of a larger buffer (Custom Shaders Patch
    // 0.3.2): the known chain replayed with the ranges (its replay checks PASS), never W3's transfer for it.
    {
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", roles.c_str(), ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_checks", L"1", ini.c_str());
        const size_t logStartX = log_text().size();
        Game gx;
        gx.cbRanges = true;
        composed = refused = 0;
        const bool ready = session(gx);
        check(ready, "the constant buffer ranges' session: Context1, buffer and targets");
        if (ready) run(gx, 160);
        a->session_destroyed();
        const auto whole = log_text();
        check(whole.size() > logStartX, "constant buffer ranges: a fresh session log");
        const std::string logx = whole.size() > logStartX ? whole.substr(logStartX) : std::string();
        std::printf("%s\n%s\n%s\n", line_of(logx, "W4 chain (session").c_str(),
                    line_of(logx, "W4 replay check (frame").c_str(), line_of(logx, "resolve draw recorded").c_str());
        check(has(logx, "(bytes 512+256 of 4096)"), "constant buffer ranges: the resolve's range said");
        check(!has(logx, "resolve pass can't be replayed") && !has(logx, "NOT replayable"),
              "constant buffer ranges: the resolve replayed");
        std::snprintf(what, sizeof(what), "constant buffer ranges: the replay checks PASS, %d of 160 composed", composed);
        check(has(logx, "W4 replay check (frame ") && !has(logx, "-> FAIL (") && !has(logx, "an exception in") &&
                  composed >= 155,
              what);
    }
    // 13. (0.9.17) The fence cycle (ac_qvfr_ab=1, 30 frames a phase, the marker, the capture) on a clean [mod_ac]: every
    // phase a..i switched in turn, the measure's lines for the eye, its focus view's scene and its focus picture, the
    // marker drawn in the eye and in the focus picture (the box covers its place here), the control, nothing broken.
    {
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab", L"1", ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab_frames", L"30", ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab_marker", L"1", ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_fence_capture", L"1", ini.c_str());
        const size_t logStartX = log_text().size();
        Game gx;
        gx.a2c = true;
        composed = refused = 0;
        check(session(gx), "the fence cycle's session: its targets");
        run(gx, 300);
        a->session_destroyed();
        const std::string logx = log_text().substr(logStartX);
        std::printf("%s\n%s\n%s\n%s\n%s\n", line_of(logx, "ac fence: on (").c_str(),
                    line_of(logx, "ac gate fence-flips control").c_str(), line_of(logx, "ac fence: measure (").c_str(),
                    line_of(logx, "ac gate fence-flips: phase=c").c_str(),
                    line_of(logx, "ac fence ab: the marker").c_str());
        bool phases = true;
        for (char p = 'a'; p <= 'i'; ++p)
            phases = phases && has(logx, (std::string("ac fence ab: phase ") + p + " (").c_str());
        check(has(logx, "ac fence: on (ac_qvfr_ab 1, session ") && phases &&
                  has(logx, "ac_w3_follow off live (was 1") && has(logx, "ac_w4 off live (was 1"),
              "the fence cycle: on, every phase a..i switched in turn (b: the box fixed, g: W4 off, each put back)");
        check(has(logx, "ac gate fence-flips control: ") && has(logx, "-> FAIL as it must"),
              "the fence cycle: the measure's control line FAILS as it must");
        check(has(logx,
                  "ac gate fence-flips: phase=a (plain QVFR as it ships, the resolve fix as ac_resolve_fix sets it) "
                  "view=eye0 frames=") &&
                  has(logx, "view=eye0_focus_scene frames=") && has(logx, "view=eye0_focus_picture frames=") &&
                  has(logx, "ac gate fence-flips summary: view=eye0 ") && has(logx, "[session ") &&
                  has(logx, "ac fence census (session "),
              "the fence cycle: the gate lines of the eye, its focus view's scene and its focus picture, the summary, "
              "the "
              "census");
        bool every = true;
        for (char p = 'a'; p <= 'i'; ++p)
            every = every && has(logx, (std::string("ac gate fence-flips: phase=") + p + " (").c_str());
        check(every && has(logx, ", dropped 0") && !has(logx, "view=eye0 frames=0 "),
              "the fence cycle: every phase measured (its lines), no read-back dropped");
        // The planes drawn with alpha-to-coverage: the census names their shader, doubled in most phases, redrawn in
        // phase c, left to the eye in phase h; sample mask 0xffffffff.
        const std::string census = line_of(logx, ", final): alpha-to-coverage pixel shader");
        std::printf("%s\n", census.c_str());
        const auto count_of = [&](const char* what) {
            const size_t at = census.find(what);
            return at == std::string::npos ? -1L : std::strtol(census.c_str() + at + std::strlen(what), nullptr, 10);
        };
        check(census != "(none)" && count_of("(doubled ") > 0 && count_of(", redrawn ") > 0 &&
                  count_of(", eye alone ") > 0 && census.find("sample masks OR 0xffffffff") != std::string::npos,
              "the fence cycle: the alpha-to-coverage planes in the census, doubled, redrawn (phase c) and left to the "
              "eye (phase h)");
        // The WARP game resolves its scene by a draw (no ResolveSubresource): the census counts eye 0's frames so.
        const std::string resolves = line_of(logx, "eye 0's scene resolved by ResolveSubresource in ");
        std::printf("%s\n", resolves.c_str());
        check(resolves.find("ResolveSubresource in 0 frames, by a draw in ") != std::string::npos &&
                  resolves.find("by a draw in 0,") == std::string::npos,
              "the fence cycle: eye 0's scene resolved by a draw, counted per frame");
        check(has(logx, "ac fence ab: the marker (session ") &&
                  line_of(logx, "ac fence ab: the marker (session ").find("NOT drawn") == std::string::npos &&
                  has(logx, "ac fence ab: the marker in focus picture 0 (session ") &&
                  line_of(logx, "the marker in focus picture 0").find(": drawn at") != std::string::npos,
              "the fence cycle: the marker drawn in the eye's resolve and in the focus picture that covers its place");
        std::snprintf(what, sizeof(what), "the fence cycle: %d of 300 frames composed, no exception, nothing given up",
                      composed);
        check(composed >= 290 && !has(logx, "an exception in") && !has(logx, "QVFR given up"), what);
    }
    // 14. (0.9.18) The resolve watch through the mod: the game resolves by ResolveSubresource in every 10th frame (both
    // eyes); ac_resolve_watch and ac_resolve_capture on, the cycle a, j, k (60 frames each): the watch names those
    // frames, measures them, captures the first; phase j resolves them with the game's resolve draw, phase k puts the box
    // after every resolve draw; nothing broken.
    {
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_w4_shaders", roles.c_str(), ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab", L"1", ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab_frames", L"60", ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_qvfr_ab_phases", L"ajkl", ini.c_str());  // (0.9.19: l)
        WritePrivateProfileStringW(L"mod_ac", L"ac_resolve_watch", L"1", ini.c_str());
        WritePrivateProfileStringW(L"mod_ac", L"ac_resolve_capture", L"1", ini.c_str());
        const size_t logStartX = log_text().size();
        Game gx;
        gx.a2c = true;
        composed = refused = 0;
        check(session(gx), "the resolve watch's session: its targets");
        for (int f = 0; f < 200; ++f) {
            gx.hwResolve = f % 10 == 9;
            run(gx, 1);
        }
        a->session_destroyed();
        const std::string logx = log_text().substr(logStartX);
        std::printf("%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n", line_of(logx, "ac resolve: on (").c_str(),
                    line_of(logx, "ac resolve: scene frame ").c_str(), line_of(logx, "ac resolve diff: ").c_str(),
                    line_of(logx, "ac resolve capture 1 (").c_str(), line_of(logx, "ac resolve trial: phase j").c_str(),
                    line_of(logx, "ac resolve trial: phase k").c_str(), line_of(logx, "ac resolve: session ").c_str(),
                    line_of(logx, "ac gate resolve-diff: ").c_str());
        size_t watched = 0, at = 0;
        while ((at = logx.find("ac resolve: scene frame ", at)) != std::string::npos) {
            watched += logx.compare(logx.find(": by ", at), 23, ": by ResolveSubresource") == 0 ? 1 : 0;
            ++at;
        }
        const auto count_after = [&](const std::string& line, const char* what) {
            const size_t p = line.find(what);
            return p == std::string::npos ? -1L : std::strtol(line.c_str() + p + std::strlen(what), nullptr, 10);
        };
        const std::string tj = line_of(logx, "ac resolve trial: phase j"),
                          tk = line_of(logx, "ac resolve trial: phase k"),
                          tl = line_of(logx, "ac resolve trial: phase l");
        // Phase j's frames: W4's resolve seeded with the game's resolve pass (its shader, not ResolveSubresource's box).
        std::string inJ = "(none)";
        for (size_t p = logx.find("; phase j [session "); p != std::string::npos && inJ == "(none)";
             p = logx.find("; phase j [session ", p + 1)) {
            const size_t s = logx.rfind('\n', p) + 1, w = logx.find("ac resolve: scene frame ", s);
            if (w < p && has(logx.substr(w, p - w), "by ResolveSubresource"))
                inJ = logx.substr(w, logx.find('\n', p) - w);
        }
        std::printf("%s\n", inJ.c_str());
        std::snprintf(
            what, sizeof(what),
            "the resolve watch: %zu eye-frames named by ResolveSubresource (40 made), phase j resolved %ld by "
            "the game's resolve draw (W4 seeded with it: %s), phase k replaced %ld resolve draws by the box; %d "
            "of 200 composed",
            watched, count_after(tj, "resolved by the game's resolve pixel shader "),
            has(inJ, "resolve (known shader, linked)") && has(inJ, "its resolve the game's") ? "yes" : "NO",
            count_after(tk, ", replaced by the box average "), composed);
        check(has(logx, "ac resolve: on (session ") && watched >= 30 && has(logx, "ac resolve diff: scene frame ") &&
                  has(logx, "ac gate resolve-diff: session=") && has(logx, "ac gate resolve-diff control: session=") &&
                  has(logx, "ac resolve: session ") &&
                  count_after(tj, "resolved by the game's resolve pixel shader ") >= 8 &&
                  has(inJ, "resolve (known shader, linked)") && has(inJ, "its resolve the game's") &&
                  count_after(tk, ", replaced by the box average ") >= 80 &&
                  count_after(tl, ", left as the plain average ") >= 2 &&
                  has(logx, "ac resolve capture 1 (scene frame ") &&
                  line_of(logx, "ac resolve capture 1 (scene frame ").find("NOT queued") == std::string::npos &&
                  composed >= 190 && !has(logx, "an exception in") && !has(logx, "QVFR given up"),
              what);
    }
    // 15. (0.9.19) The resolve fix on the default path: a clean [mod_ac] (no key at all, no diagnostic), the fence game;
    // the game resolves by ResolveSubresource in frame 0 (before any resolve draw: the plain average, counted) and in
    // every 10th frame from 109 on (the chain proven by then). The eyes' finals and view 0's focus picture of frames 199
    // and 289 against the frames before (a still scene): the same within a step; the control (ac_resolve_fix=0): they
    // differ (W0's plain average, W4's box).
    {
        struct FixSession {
            std::string log;
            int eyeWorst = 0, focusWorst = 0;
            bool read = true;
        };
        const auto fix_session = [&](const wchar_t* fix) {
            FixSession out;
            WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
            if (fix) WritePrivateProfileStringW(L"mod_ac", L"ac_resolve_fix", fix, ini.c_str());
            const size_t logAt = log_text().size();
            Game gx;
            gx.a2c = true;
            composed = refused = 0;
            check(session(gx), "the resolve fix's session: its targets");
            std::vector<uint8_t> eyes[2][2], focus[2];
            for (int f = 0; f < 300; ++f) {
                gx.hwResolve = f == 0 || (f >= 100 && f % 10 == 9);
                run(gx, 1);
                const int k = f == 198 || f == 288 ? 0 : f == 199 || f == 289 ? 1 : -1;
                if (k < 0) continue;
                host.d3d11_hooks_bypass(1);
                UINT ew = 0, eh = 0;
                const std::vector<uint8_t> e0 = gpu.read(gx.finalTex[0].Get(), 4, ew, eh),
                                           e1 = gpu.read(gx.finalTex[1].Get(), 4, ew, eh);
                const std::vector<uint8_t> atl = atlas ? gpu.read(atlas, 4, aw, ah) : std::vector<uint8_t>();
                host.d3d11_hooks_bypass(0);
                eyes[k][0] = e0;
                eyes[k][1] = e1;
                focus[k] = atl;
                if (k == 1) {  // (the pair: the frame before against the ResolveSubresource frame)
                    double m = 0, p = 0;
                    int w0 = 255, w1 = 255, wf = 255;
                    const bool ok = eyes[0][0].size() == static_cast<size_t>(W) * H * 4 &&
                                    eyes[1][0].size() == eyes[0][0].size() && focus[0].size() == focus[1].size() &&
                                    aw >= 2 * W && ah >= 2 * H && focus[1].size() == static_cast<size_t>(aw) * ah * 4;
                    if (ok) {
                        diff(eyes[0][0], W, 0, 0, eyes[1][0], W, 0, 0, W, H, m, p, w0);
                        diff(eyes[0][1], W, 0, 0, eyes[1][1], W, 0, 0, W, H, m, p, w1);
                        diff(focus[0], aw, 0, ah / 2, focus[1], aw, 0, ah / 2, FW, FH, m, p, wf);
                    }
                    out.read = out.read && ok;
                    out.eyeWorst = (std::max)({out.eyeWorst, w0, w1});
                    out.focusWorst = (std::max)(out.focusWorst, wf);
                }
            }
            a->session_destroyed();
            out.log = log_text().substr(logAt);
            return out;
        };
        const FixSession on = fix_session(nullptr), off = fix_session(L"0");
        WritePrivateProfileStringW(L"mod_ac", nullptr, nullptr, ini.c_str());
        // (the session's last line: the final one; the whole line around a part)
        const auto last_of = [](const std::string& log, const char* s) {
            const size_t at = log.rfind(s);
            return at == std::string::npos ? std::string("(none)") : log.substr(at, log.find('\n', at) - at);
        };
        const auto whole_of = [](const std::string& log, const char* s) {
            const size_t at = log.find(s);
            if (at == std::string::npos) return std::string("(none)");
            const size_t b = log.rfind('\n', at) + 1;
            return log.substr(b, log.find('\n', at) - b);
        };
        const std::string fl = last_of(on.log, "ac resolve fix: session "),
                          offLine = last_of(off.log, "ac resolve fix: session ");
        std::printf("%s\n%s\n%s\n%s\n%s\n%s\n%s\n", whole_of(on.log, "ac resolve fix: on (").c_str(),
                    whole_of(on.log, "ac resolve fix: the game's resolve draw recorded first").c_str(),
                    whole_of(on.log, "(before a resolve draw was seen) (session").c_str(),
                    whole_of(on.log, ": resolved the game's way (session").c_str(), fl.c_str(),
                    whole_of(off.log, "ac resolve fix: off (ac_resolve_fix 0").c_str(), offLine.c_str());
        check(fl.find("[final]") != std::string::npos && offLine.find("[final]") != std::string::npos,
              "the resolve fix: the session's final lines");
        const auto count_after = [&](const std::string& line, const char* what) {
            const size_t p = line.find(what);
            return p == std::string::npos ? -1L : std::strtol(line.c_str() + p + std::strlen(what), nullptr, 10);
        };
        const long fixedN = count_after(fl, "resolved the game's way "),
                   before = count_after(fl,
                                        "before a resolve draw "
                                        "was seen "),
                   followed = count_after(fl, "the focus picture followed in ");
        const bool pass = on.read && fixedN == 40 && before == 2 && followed == 40 && on.eyeWorst <= 1 &&
                          on.focusWorst <= 1 && has(on.log, "ac resolve fix: on (ac_resolve_fix 1, session ") &&
                          !has(on.log, "ac resolve: on (") && !has(on.log, "ac fence: on (");
        std::snprintf(what, sizeof(what),
                      "ac_w4_warp gate resolve-fix: a clean [mod_ac]: resolved the game's way %ld of 40 eye-frames, "
                      "before a resolve draw was seen %ld, the focus picture by W4's replay of it %ld; frames 199 and "
                      "289 against the frames before: the eyes' finals worst %d, view 0's focus picture worst %d -> %s",
                      fixedN, before, followed, on.eyeWorst, on.focusWorst, pass ? "PASS" : "CHECK");
        std::printf("%s\n", what);
        check(pass, what);
        const bool fails = off.read && count_after(offLine, "resolved the game's way ") == 0 &&
                           count_after(offLine, "the fix off ") == 42 && off.eyeWorst >= 4 && off.focusWorst >= 4;
        std::snprintf(
            what, sizeof(what),
            "ac_w4_warp gate resolve-fix control: ac_resolve_fix=0: the fix off %ld; the eyes' finals worst %d, "
            "the focus picture worst %d against the frames before -> %s",
            count_after(offLine, "the fix off "), off.eyeWorst, off.focusWorst,
            fails ? "FAIL as it must" : "CHECK (no difference: the measure can't tell)");
        std::printf("%s\n", what);
        check(fails, what);
        check(!has(on.log, "an exception in") && !has(off.log, "an exception in") && !has(on.log, "QVFR given up"),
              "the resolve fix: no exception, nothing given up");
    }
    DeleteFileW(ini.c_str());
    return test_result();
}
