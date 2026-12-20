// Assetto Corsa's mod 0.9.14 (sim-qvfr-ac.dll, built with the SDK alone) on a WARP device through the core's real hooks,
// its real vector helper and its real upscaler service (NGX replaced by the service's fake): other cars' own motion as
// moving volumes (ac_cars, on with ac_framegen and ac_upscale). A synthetic frame of the game's shape (as
// ac_dlss_warp_test's: cbCamera written by Map(WRITE_DISCARD), the widened 4x MSAA scene and depth, a resolve, a tone pass
// and a final) whose scene is a static world (a far wall, the ground) and two cars driving side-on to the camera (0.9.15:
// two models, one y up and one z up, each a body mesh and four wheels of one mesh spinning through their own world matrices
// as they roll; the meshes hold their real positions, which the mod reads back for each model's volumes), every object's world
// matrix written by Map(WRITE_DISCARD) into one 80-byte cbPerObject (vertex slot 1, as the game's), the cars' draws
// binding one buffer more (PS b6, 304 bytes: the census's draw-time rule), the two cars drawn in alternating order (as
// identical cars swap in the game). The camera stays still: the world's vectors are zero, the cars' are their motion.
// Checked:
//  - the learning line (two cars, one model, eight wheels of radius 0.30 from speed over spin, the box from the hubs,
//    contiguous) and the session verdict (wheels with their body as parent);
//  - the helper's own lines: the volumes taken by frame generation's and the upscaler's calls, from the mod's GPU buffer,
//    column-major, paired by nearest; the late probe paired through a parent;
//  - every texel of the cars' bodies and near wheels in view 0 (an eye) against the analytic answer (the point from the
//    depth through the jittered projection it was drawn with, moved back through the object's own world matrices, both
//    places unjittered): frame generation's vectors (framegen_view) and the upscaler's (the fake's input);
//  - the gate's lines at the session's end: fg-objects PASS and its control FAIL as it must;
//  - the control session, ac_cars=0: no volume handed, no "ac cars" line, the vectors on the cars the world's (zero) and
//    wrong by the cars' motion -> FAIL as it must.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "engine/dlss_settings.h"
#include "engine/upscale_service.h"
#include "engine/vectors_service.h"
#include "games/ac/game.h"
#include "games/ac/mod_fgen_draw.h"
#include "games/ac/mod_upscale_measure.h"
#include "layer/views4_internal.h"
#include "log.h"
#include "mod_api/host_services.h"
#include "mod_api/mod_loader.h"
#include "mod_api/plugin_adapter.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace up = simqvfr::upscale;

namespace {

constexpr char kShaders[] = R"(
cbuffer Camera : register(b0) { float4 cam[20]; };
cbuffer Object : register(b1) { float4 wrow[3]; float4 pad[2]; };
cbuffer Shape : register(b2) { float4 rect; float4 tone; float4 axes; };  // axes.x 1: the rect in the object's x-z
struct V { float4 pos : SV_Position; float2 obj : TEXCOORD0; };
V VsObject(uint id : SV_VertexID) {
    const float2 c[6] = {float2(0, 0), float2(0, 1), float2(1, 0), float2(1, 0), float2(0, 1), float2(1, 1)};
    float2 t = c[id % 6];
    float2 r = float2(lerp(rect.x, rect.z, t.x), lerp(rect.y, rect.w, t.y));
    float4 p = axes.x > 0.5 ? float4(r.x, 0, r.y, 1) : float4(r, 0, 1);
    // cbPerObject as the game stores it: float4 j the coefficients of output j.
    float4 w = float4(dot(wrow[0], p), dot(wrow[1], p), dot(wrow[2], p), 1);
    float4 v = float4(dot(cam[0], w), dot(cam[1], w), dot(cam[2], w), dot(cam[3], w));
    V o;
    o.pos = float4(dot(cam[4], v), dot(cam[5], v), dot(cam[6], v), dot(cam[7], v));
    o.obj = r;
    return o;
}
float4 PsObject(V v) : SV_Target {
    float s = 0.5 + 0.5 * sin(v.obj.x * tone.x + tone.z) * cos(v.obj.y * tone.y - tone.z);
    return float4(s * 2.0 + 0.05, s * 1.2 + 0.1, (1 - s) * 1.5 + 0.02, 1) * tone.w;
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
SamplerState pointClamp : register(s0);
struct T5 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;
            float4 t4 : TEXCOORD4; float4 pos : SV_Position; };
T5 VsTone(uint id : SV_VertexID) {
    T5 o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.t0 = o.t1 = o.t2 = o.t3 = o.t4 = float4(uv, 0, 0);
    return o;
}
struct P5 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 t4 : TEXCOORD4; };
float4 PsTone(P5 i) : SV_Target {
    float3 c = res.SampleLevel(pointClamp, i.t0.xy, 0).rgb;
    return float4(c / (1 + c), 1);
}
struct T4 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 pos : SV_Position; };
T4 VsFinal(uint id : SV_VertexID) {
    T4 o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.t0 = o.t1 = o.t2 = o.t3 = float4(uv, 0, 0);
    return o;
}
struct P4 { float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; };
float4 PsCopy(P4 i) : SV_Target { return res.SampleLevel(pointClamp, i.t0.xy, 0); }
)";

std::vector<uint8_t> compile(const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "ac_cars", nullptr, nullptr, entry, profile, 0, 0, &code,
                          &errors))) {
        if (errors) std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

constexpr float kEye[2][4] = {{-1.2f, 0.9f, 1.0f, -1.1f}, {-0.9f, 1.2f, 1.0f, -1.1f}};
constexpr float kNear = 0.05f, kFar = 15000.0f, kIpd = 0.064f;
constexpr float kHead[3] = {0, 1.2f, 0};

// cbCamera from the edges the game was located with (tangents left, right, up, down), as Assetto Corsa builds it.
void camera_for(const float (&e)[4], const float (&pos)[3], float w, float h, float (&cam)[80]) {
    std::memset(cam, 0, sizeof(cam));
    cam[0] = 1, cam[3] = -pos[0];
    cam[5] = 1, cam[7] = -pos[1];
    cam[10] = 1, cam[11] = -pos[2];
    cam[15] = 1;
    const float A = kFar / (kFar - kNear), B = -kNear * kFar / (kFar - kNear);
    cam[16] = 2 / (e[1] - e[0]);
    cam[18] = (e[1] + e[0]) / (e[1] - e[0]);
    cam[21] = 2 / (e[2] - e[3]);
    cam[22] = (e[2] + e[3]) / (e[2] - e[3]);
    cam[26] = -A;
    cam[27] = B;
    cam[30] = -1;
    cam[48] = pos[0], cam[49] = pos[1], cam[50] = pos[2];
    cam[52] = kNear;
    cam[53] = kFar;
    cam[56] = w;
    cam[57] = h;
}

// An affine transform (column vectors: out = R in + t), doubles.
struct Aff {
    double r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    double t[3] = {};
};
Aff mul(const Aff& a, const Aff& b) {
    Aff o;
    for (int j = 0; j < 3; ++j) {
        for (int k = 0; k < 3; ++k) {
            double s = 0;
            for (int i = 0; i < 3; ++i) s += a.r[3 * j + i] * b.r[3 * i + k];
            o.r[3 * j + k] = s;
        }
        o.t[j] = a.t[j] + a.r[3 * j] * b.t[0] + a.r[3 * j + 1] * b.t[1] + a.r[3 * j + 2] * b.t[2];
    }
    return o;
}
Aff inverse_rigid(const Aff& a) {
    Aff o;
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 3; ++k) o.r[3 * j + k] = a.r[3 * k + j];
    for (int j = 0; j < 3; ++j) o.t[j] = -(o.r[3 * j] * a.t[0] + o.r[3 * j + 1] * a.t[1] + o.r[3 * j + 2] * a.t[2]);
    return o;
}
void apply(const Aff& a, const double (&p)[3], double (&o)[3]) {
    for (int j = 0; j < 3; ++j) o[j] = a.r[3 * j] * p[0] + a.r[3 * j + 1] * p[1] + a.r[3 * j + 2] * p[2] + a.t[j];
}
Aff rz(double angle, double x, double y, double z) {
    Aff a;
    const double c = std::cos(angle), s = std::sin(angle);
    const double r[9] = {c, -s, 0, s, c, 0, 0, 0, 1};
    std::copy(r, r + 9, a.r);
    a.t[0] = x, a.t[1] = y, a.t[2] = z;
    return a;
}

// The cars, two models of different axis conventions (0.9.15): car 0 body space x forward (world +x), y up (the origin on
// the ground), z across (towards the camera), the hubs at (+-1.35, 0.30, +-0.80), each wheel turned by -travel / radius
// about its axle (z); car 1 x forward, z up, y across (its body's y the world's -z: towards the camera is -y), the hubs at
// (+-1.35, -+0.80, 0.30), each wheel turned by travel / radius about its axle (y). The wheels' radius 0.30. Each model's
// meshes hold their real positions (float3 at byte 0): the mod reads their bounds.
constexpr double kRadius = 0.30;
constexpr double kHubs[4][3] = {{1.35, 0.30, 0.80}, {-1.35, 0.30, 0.80}, {1.35, 0.30, -0.80}, {-1.35, 0.30, -0.80}};
constexpr double kHubsZ[4][3] = {{1.35, -0.80, 0.30}, {-1.35, -0.80, 0.30}, {1.35, 0.80, 0.30}, {-1.35, 0.80, 0.30}};
Aff ry_at(double angle, double x, double y, double z) {
    Aff a;
    const double c = std::cos(angle), s = std::sin(angle);
    const double r[9] = {c, 0, s, 0, 1, 0, -s, 0, c};
    std::copy(r, r + 9, a.r);
    a.t[0] = x, a.t[1] = y, a.t[2] = z;
    return a;
}
constexpr double kCarZ[2] = {-8.0, -12.0}, kCarX0[2] = {-1.5, 1.0};
constexpr double kStep = 0.12;  // metres a frame
constexpr int kHalfPeriod = 25;
// Car k's travel at frame f: back and forth along x (triangle wave).
double travel(int f) {
    const int p = f % (2 * kHalfPeriod);
    return kStep * (p < kHalfPeriod ? p : 2 * kHalfPeriod - p);
}
Aff body_at(int k, int f) {
    Aff a = rz(0, kCarX0[k] + travel(f), 0, kCarZ[k]);
    if (k == 1) {  // z up: the body's z the world's y, its y the world's -z
        const double r[9] = {1, 0, 0, 0, 0, 1, 0, -1, 0};
        std::copy(r, r + 9, a.r);
    }
    return a;
}
Aff wheel_at(int k, int w, int f) {
    if (k == 1) return mul(body_at(k, f), ry_at(travel(f) / kRadius, kHubsZ[w][0], kHubsZ[w][1], kHubsZ[w][2]));
    return mul(body_at(k, f), rz(-travel(f) / kRadius, kHubs[w][0], kHubs[w][1], kHubs[w][2]));
}
// The meshes' shapes in object space (x0, y0, x1, y1 in the object's z = 0 plane).
constexpr float kBodyRect[4] = {-2.1f, 0.2f, 2.1f, 1.3f}, kWheelRect[4] = {-0.2f, -0.2f, 0.2f, 0.2f};

struct Gpu {
    ID3D11Device* d = nullptr;
    ID3D11DeviceContext* c = nullptr;
    ComPtr<ID3D11VertexShader> objVs, fullVs, toneVs, finalVs;
    ComPtr<ID3D11PixelShader> objPs, resolvePs, tonePs, finalPs;
    ComPtr<ID3D11Buffer> camera, object, shape, carFlex, vbWall, vbGround, vbBody[2], vbWheel[2];
    ComPtr<ID3D11SamplerState> pointClamp;
    bool make() {
        const auto ov = compile("VsObject", "vs_5_0"), op = compile("PsObject", "ps_5_0"),
                   fv = compile("VsFull", "vs_5_0"), rp = compile("PsResolve", "ps_5_0"),
                   tv = compile("VsTone", "vs_5_0"), tp = compile("PsTone", "ps_5_0"),
                   nv = compile("VsFinal", "vs_5_0"), np = compile("PsCopy", "ps_5_0");
        for (const auto* b : {&ov, &op, &fv, &rp, &tv, &tp, &nv, &np})
            if (b->empty()) return false;
        const D3D11_BUFFER_DESC cb = {320, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0,
                                      0};
        const D3D11_BUFFER_DESC ob = {80, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0,
                                      0};
        const D3D11_BUFFER_DESC sb = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC fb = {304, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC vb = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        return SUCCEEDED(d->CreateVertexShader(ov.data(), ov.size(), nullptr, &objVs)) &&
               SUCCEEDED(d->CreatePixelShader(op.data(), op.size(), nullptr, &objPs)) &&
               SUCCEEDED(d->CreateVertexShader(fv.data(), fv.size(), nullptr, &fullVs)) &&
               SUCCEEDED(d->CreatePixelShader(rp.data(), rp.size(), nullptr, &resolvePs)) &&
               SUCCEEDED(d->CreateVertexShader(tv.data(), tv.size(), nullptr, &toneVs)) &&
               SUCCEEDED(d->CreatePixelShader(tp.data(), tp.size(), nullptr, &tonePs)) &&
               SUCCEEDED(d->CreateVertexShader(nv.data(), nv.size(), nullptr, &finalVs)) &&
               SUCCEEDED(d->CreatePixelShader(np.data(), np.size(), nullptr, &finalPs)) &&
               SUCCEEDED(d->CreateSamplerState(&sd, &pointClamp)) &&
               SUCCEEDED(d->CreateBuffer(&cb, nullptr, &camera)) && SUCCEEDED(d->CreateBuffer(&ob, nullptr, &object)) &&
               SUCCEEDED(d->CreateBuffer(&sb, nullptr, &shape)) && SUCCEEDED(d->CreateBuffer(&fb, nullptr, &carFlex)) &&
               SUCCEEDED(d->CreateBuffer(&vb, nullptr, &vbWall)) &&
               SUCCEEDED(d->CreateBuffer(&vb, nullptr, &vbGround)) && mesh(kBodyRect, 600, false, vbBody[0]) &&
               mesh(kBodyRect, 600, true, vbBody[1]) && mesh(kWheelRect, 6, false, vbWheel[0]) &&
               mesh(kWheelRect, 6, true, vbWheel[1]);
    }
    // A mesh's vertex buffer: `count` vertices (stride 16), POSITION float3 at byte 0, the corners the shader draws
    // (vertex i the corner i % 6 of `rect`, in the object's x-y plane or with `xz` its x-z plane).
    bool mesh(const float (&rect)[4], UINT count, bool xz, ComPtr<ID3D11Buffer>& out) {
        const float corner[6][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 0}, {0, 1}, {1, 1}};
        std::vector<float> v(static_cast<size_t>(count) * 4, 0.0f);
        for (UINT i = 0; i < count; ++i) {
            const float x = rect[0] + (rect[2] - rect[0]) * corner[i % 6][0],
                        y = rect[1] + (rect[3] - rect[1]) * corner[i % 6][1];
            v[4 * i] = x;
            v[4 * i + (xz ? 2 : 1)] = y;
        }
        const D3D11_BUFFER_DESC bd = {count * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {v.data(), 0, 0};
        return SUCCEEDED(d->CreateBuffer(&bd, &init, &out));
    }
    bool texture(UINT w, UINT h, DXGI_FORMAT f, UINT samples, UINT bind, ComPtr<ID3D11Texture2D>& t) {
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, f, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        return SUCCEEDED(d->CreateTexture2D(&td, nullptr, &t));
    }
    template <class T>
    std::vector<T> read(ID3D11Resource* r, UINT channels, UINT& w, UINT& h) {
        ComPtr<ID3D11Texture2D> t;
        std::vector<T> px;
        if (!r || FAILED(r->QueryInterface(IID_PPV_ARGS(&t)))) return px;
        D3D11_TEXTURE2D_DESC td = {};
        t->GetDesc(&td);
        w = td.Width;
        h = td.Height;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> s;
        if (FAILED(d->CreateTexture2D(&td, nullptr, &s))) return px;
        c->CopyResource(s.Get(), t.Get());
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return px;
        px.resize(static_cast<size_t>(td.Width) * td.Height * channels);
        for (UINT y = 0; y < td.Height; ++y)
            std::memcpy(px.data() + static_cast<size_t>(y) * td.Width * channels,
                        static_cast<uint8_t*>(m.pData) + y * m.RowPitch, sizeof(T) * td.Width * channels);
        c->Unmap(s.Get(), 0);
        return px;
    }
    // One object's draw: its world matrix by Map(WRITE_DISCARD) into cbPerObject (float4 j output j's coefficients),
    // its shape, its mesh (a vertex buffer of its own: the mod's mesh identity), `count` vertices.
    void object_draw(const Aff& w, const float (&rect)[4], const float (&tone)[4], ID3D11Buffer* mesh, UINT count,
                     bool car, bool xz = false) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(c->Map(object.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float o[20] = {};
            for (int j = 0; j < 3; ++j) {
                for (int k = 0; k < 3; ++k) o[4 * j + k] = static_cast<float>(w.r[3 * j + k]);
                o[4 * j + 3] = static_cast<float>(w.t[j]);
            }
            o[15] = 1;
            std::memcpy(m.pData, o, sizeof(o));
            c->Unmap(object.Get(), 0);
        }
        const float s[12] = {rect[0], rect[1], rect[2],          rect[3], tone[0], tone[1],
                             tone[2], tone[3], xz ? 1.0f : 0.0f, 0,       0,       0};
        c->UpdateSubresource(shape.Get(), 0, nullptr, s, 0, 0);
        ID3D11Buffer* flex = car ? carFlex.Get() : nullptr;
        c->PSSetConstantBuffers(6, 1, &flex);
        const UINT stride = 16, offset = 0;
        c->IASetVertexBuffers(0, 1, &mesh, &stride, &offset);
        c->Draw(count, 0);
    }
};

struct Game {
    Gpu* g = nullptr;
    UINT W = 0, H = 0;
    ComPtr<ID3D11Texture2D> scene, depth, resolve, tone, finalTex[2], swap[2][3];
    ComPtr<ID3D11RenderTargetView> sceneRtv, resolveRtv, toneRtv, finalRtv[2];
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv, resolveSrv, toneSrv;
    int frames = 0;
    bool make() {
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bool ok = g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, rs, scene) &&
                  g->texture(W, H, DXGI_FORMAT_R32_TYPELESS, 4, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                             depth) &&
                  g->texture(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, rs, resolve) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, tone) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[0]) &&
                  g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, rs, finalTex[1]);
        for (int v = 0; v < 2; ++v)
            for (int i = 0; i < 3; ++i) ok = ok && g->texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, rs, swap[v][i]);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        ID3D11Device* d = g->d;
        return ok && SUCCEEDED(d->CreateRenderTargetView(scene.Get(), nullptr, &sceneRtv)) &&
               SUCCEEDED(d->CreateDepthStencilView(depth.Get(), &dd, &dsv)) &&
               SUCCEEDED(d->CreateShaderResourceView(scene.Get(), nullptr, &sceneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(resolve.Get(), nullptr, &resolveRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(resolve.Get(), nullptr, &resolveSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(tone.Get(), nullptr, &toneRtv)) &&
               SUCCEEDED(d->CreateShaderResourceView(tone.Get(), nullptr, &toneSrv)) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[0].Get(), nullptr, &finalRtv[0])) &&
               SUCCEEDED(d->CreateRenderTargetView(finalTex[1].Get(), nullptr, &finalRtv[1]));
    }
    void viewport() {
        const D3D11_VIEWPORT v = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        g->c->RSSetViewports(1, &v);
    }
    // The scene of frame `f` (the cars' places), drawn from the located (jittered) FOV.
    void frame(int f, const float (&located)[2][4]) {
        ID3D11DeviceContext* c = g->c;
        const float black[4] = {0, 0, 0, 0};
        ID3D11ShaderResourceView* none[2] = {};
        for (int eye = 0; eye < 2; ++eye) {
            const float pos[3] = {kHead[0] + (eye ? kIpd / 2 : -kIpd / 2), kHead[1], kHead[2]};
            float cam[80];
            camera_for(located[eye], pos, static_cast<float>(W), static_cast<float>(H), cam);
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(c->Map(g->camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, cam, sizeof(cam));
                c->Unmap(g->camera.Get(), 0);
            }
            ID3D11RenderTargetView* r = sceneRtv.Get();
            c->OMSetRenderTargets(1, &r, dsv.Get());
            viewport();
            c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
            c->ClearRenderTargetView(sceneRtv.Get(), black);
            ID3D11Buffer* cbs[3] = {g->camera.Get(), g->object.Get(), g->shape.Get()};
            c->VSSetConstantBuffers(0, 3, cbs);
            c->PSSetConstantBuffers(0, 3, cbs);
            c->IASetInputLayout(nullptr);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            c->VSSetShader(g->objVs.Get(), nullptr, 0);
            c->PSSetShader(g->objPs.Get(), nullptr, 0);
            // The static world: a far wall, the ground (the object's y along the world's -z).
            const float wall[4] = {-60, -10, 60, 40}, wallTone[4] = {7, 5, 0.3f, 1};
            g->object_draw(rz(0, 0, 0, -40), wall, wallTone, g->vbWall.Get(), 6, false);
            Aff ground;
            const double gr[9] = {1, 0, 0, 0, 0, 1, 0, -1, 0};
            std::copy(gr, gr + 9, ground.r);
            const float groundRect[4] = {-60, 0, 60, 40}, groundTone[4] = {3, 3, 1.1f, 0.8f};
            g->object_draw(ground, groundRect, groundTone, g->vbGround.Get(), 6, false);
            // The two cars, in alternating order (identical cars swap in the pass): each its body (600 vertices: the
            // body's mesh carries most of the car's indices), then its four wheels.
            const float bodyTone[4] = {9, 7, 0.7f, 1.2f}, wheelTone[4] = {31, 29, 1.9f, 1.0f};
            for (int n = 0; n < 2; ++n) {
                const int k = (f / 7) % 2 ? 1 - n : n;
                g->object_draw(body_at(k, f), kBodyRect, bodyTone, g->vbBody[k].Get(), 600, true, k == 1);
                for (int w = 0; w < 4; ++w)
                    g->object_draw(wheel_at(k, w, f), kWheelRect, wheelTone, g->vbWheel[k].Get(), 6, true, k == 1);
            }
            ID3D11Buffer* noVb = nullptr;
            const UINT zero = 0;
            c->IASetVertexBuffers(0, 1, &noVb, &zero, &zero);
            ID3D11Buffer* noCb = nullptr;
            c->PSSetConstantBuffers(6, 1, &noCb);
            r = resolveRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->fullVs.Get(), nullptr, 0);
            c->PSSetShader(g->resolvePs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* s = sceneSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            ID3D11SamplerState* smp = g->pointClamp.Get();
            c->PSSetSamplers(0, 1, &smp);
            r = toneRtv.Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->toneVs.Get(), nullptr, 0);
            c->PSSetShader(g->tonePs.Get(), nullptr, 0);
            s = resolveSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            r = finalRtv[eye].Get();
            c->OMSetRenderTargets(1, &r, nullptr);
            viewport();
            c->VSSetShader(g->finalVs.Get(), nullptr, 0);
            c->PSSetShader(g->finalPs.Get(), nullptr, 0);
            s = toneSrv.Get();
            c->PSSetShaderResources(0, 1, &s);
            c->Draw(3, 0);
            c->PSSetShaderResources(0, 2, none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            c->CopyResource(swap[eye][frames % 3].Get(), finalTex[eye].Get());
        }
        ++frames;
    }
};

std::string log_text() {
    return read_text(simqvfr::log_file());
}

// The fake upscaler: the output cleared; view 0's vectors and depth (the core's, as the service hands them) kept.
bool keepVectors = false;
ComPtr<ID3D11Texture2D> upVectors, upDepth;
uint64_t evaluations = 0;
void keep(ID3D11DeviceContext* context, ID3D11Texture2D* src, ComPtr<ID3D11Texture2D>& dst) {
    if (!src) return;
    D3D11_TEXTURE2D_DESC td = {};
    src->GetDesc(&td);
    D3D11_TEXTURE2D_DESC have = {};
    if (dst) dst->GetDesc(&have);
    if (!dst || have.Width != td.Width || have.Height != td.Height || have.Format != td.Format) {
        dst.Reset();
        td.BindFlags = 0;
        td.MiscFlags = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.CPUAccessFlags = 0;
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (FAILED(device->CreateTexture2D(&td, nullptr, &dst))) return;
    }
    context->CopyResource(dst.Get(), src);
}
// 0.9.15: which view's inputs are kept (the eye drawn last: the game's depth then still holds its samples), the jitter
// handed, the focus view 2's colour and depth (the mask hole's check).
int keepView = 0;
uint64_t eyeEvals = 0, eyeEvalsJittered = 0;
bool keepFocus = false;
ComPtr<ID3D11Texture2D> focusColour, focusDepth;
unsigned focusW = 0, focusH = 0;
bool fake_evaluate(ID3D11DeviceContext* context, const up::testing::Eval& e) {
    ++evaluations;
    if (e.view <= 1) {
        ++eyeEvals;
        eyeEvalsJittered += e.jitterX != 0 || e.jitterY != 0 ? 1 : 0;
    }
    if (keepVectors && e.view == keepView) {
        keep(context, e.vectors, upVectors);
        keep(context, e.depth, upDepth);
    }
    if (keepFocus && e.view == 2) {
        ComPtr<ID3D11Texture2D> c;
        if (e.colour && SUCCEEDED(e.colour->QueryInterface(IID_PPV_ARGS(&c)))) keep(context, c.Get(), focusColour);
        keep(context, e.depth, focusDepth);
        focusW = e.width;
        focusH = e.height;
    }
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11RenderTargetView> rtv;
    device->CreateRenderTargetView(e.output, nullptr, &rtv);
    const float grey[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    if (rtv) context->ClearRenderTargetView(rtv.Get(), grey);
    return true;
}

float half_to_float(uint16_t hv) {
    const uint32_t s = (hv >> 15) & 1, e = (hv >> 10) & 31, m = hv & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                     : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

// Which object a world point lies on: 0 none, 1 + 2 k car k's body, 2 + 2 k car k's near wheel; `obj` its world matrix now and
// `before` the frame before's.
int object_of(const double (&p)[3], int f, Aff& obj, Aff& before) {
    for (int k = 0; k < 2; ++k) {
        const int thin = k == 1 ? 1 : 2, tall = k == 1 ? 2 : 1;  // (the plane's normal, and the rect's second axis)
        for (int w = 0; w < 2; ++w) {  // (the near wheels: towards the camera, before the body)
            const Aff now = wheel_at(k, w, f);
            double q[3];
            apply(inverse_rigid(now), p, q);
            // (a tyre is round: the square's corners past 0.2 aren't judged, the cylinder from its bounds is 0.2)
            if (std::fabs(q[thin]) < 0.02 && std::hypot(q[0], q[tall]) <= 0.2) {
                obj = now;
                before = wheel_at(k, w, f - 1);
                return 2 + 2 * k;
            }
        }
        const Aff now = body_at(k, f);
        double q[3];
        apply(inverse_rigid(now), p, q);
        if (std::fabs(q[thin]) < 0.02 && q[0] >= kBodyRect[0] && q[0] <= kBodyRect[2] && q[tall] >= kBodyRect[1] &&
            q[tall] <= kBodyRect[3]) {
            obj = now;
            before = body_at(k, f - 1);
            return 1 + 2 * k;
        }
    }
    return 0;
}

// The cars' texels of view 0 against the analytic answer. `located` the jittered edges eye 0 was drawn with at frame
// `f`; a texel's point from its depth through them, its place now and before through the unjittered edges (kEye[0]).
struct CarCheck {
    size_t body = 0, wheel = 0, bad = 0;
    std::string firstBad;
    double worstBody = 0, worstWheel = 0, meanMotion = 0;
};
CarCheck check_cars(const std::vector<uint16_t>& mv, const std::vector<float>& dv, UINT w, UINT h, int f,
                    const float (&located)[4]) {
    CarCheck r;
    if (mv.size() != static_cast<size_t>(w) * h * 2 || dv.size() != static_cast<size_t>(w) * h) return r;
    const double a = kFar / (static_cast<double>(kFar) - kNear),
                 b = -static_cast<double>(kNear) * kFar / (kFar - kNear);
    const double eye[3] = {kHead[0] - kIpd / 2, kHead[1], kHead[2]};
    const float* e0 = kEye[0];
    const auto project = [&](const double (&p)[3], double& px, double& py) {
        const double vx = p[0] - eye[0], vy = p[1] - eye[1], dist = -(p[2] - eye[2]);
        const double nx = (2 * vx / dist - (e0[1] + e0[0])) / (e0[1] - e0[0]);
        const double ny = (2 * vy / dist - (e0[2] + e0[3])) / (e0[2] - e0[3]);
        px = (nx + 1) / 2 * w;
        py = (1 - ny) / 2 * h;
    };
    std::vector<int> kind(static_cast<size_t>(w) * h, 0);
    std::vector<Aff> objs(kind.size()), befores(kind.size());
    std::vector<std::array<double, 3>> pts(kind.size());
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const double dist = b / (dv[i] - a);
            if (!(dist > 0.1 && dist < 100)) continue;
            const double nx = (x + 0.5) / w * 2 - 1, ny = 1 - (y + 0.5) / h * 2;
            const double tx = (nx * (located[1] - located[0]) + (located[1] + located[0])) / 2;
            const double ty = (ny * (located[2] - located[3]) + (located[2] + located[3])) / 2;
            const double p[3] = {eye[0] + tx * dist, eye[1] + ty * dist, eye[2] - dist};
            kind[i] = object_of(p, f, objs[i], befores[i]);
            pts[i] = {p[0], p[1], p[2]};
        }
    double motion = 0;
    for (UINT y = 2; y + 2 < h; ++y)
        for (UINT x = 2; x + 2 < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            if (!kind[i]) continue;
            bool inner = true;  // (the texel and its 3x3 neighbours on the same object: no edge)
            for (int dy = -1; dy <= 1 && inner; ++dy)
                for (int dx = -1; dx <= 1 && inner; ++dx) inner = kind[i + static_cast<size_t>(dy) * w + dx] == kind[i];
            if (!inner) continue;
            const double p[3] = {pts[i][0], pts[i][1], pts[i][2]};
            double q[3], pb[3], nowX, nowY, beX, beY;
            apply(inverse_rigid(objs[i]), p, q);
            apply(befores[i], q, pb);
            project(p, nowX, nowY);
            project(pb, beX, beY);
            const double ex = beX - nowX, ey = beY - nowY;
            const double vx = half_to_float(mv[2 * i]), vy = half_to_float(mv[2 * i + 1]);
            const double err = std::fmax(std::fabs(vx - ex), std::fabs(vy - ey));
            motion += std::hypot(ex, ey);
            if (err > 0.05 && r.bad++ < 3)
                r.firstBad += "(" + std::to_string(x) + "," + std::to_string(y) + " kind " + std::to_string(kind[i]) +
                              " vector " + std::to_string(vx) + "," + std::to_string(vy) + " wanted " +
                              std::to_string(ex) + "," + std::to_string(ey) + ") ";
            if (kind[i] % 2 == 1) {
                ++r.body;
                r.worstBody = std::fmax(r.worstBody, err);
            } else {
                ++r.wheel;
                r.worstWheel = std::fmax(r.worstWheel, err);
            }
        }
    r.meanMotion = r.body + r.wheel ? motion / static_cast<double>(r.body + r.wheel) : 0;
    return r;
}

simqvfr::DlssSettings settings(bool on, int focusScale) {
    simqvfr::DlssSettings s;
    s.on = on;
    s.focusScale = focusScale;
    return s;
}

// ---- 0.9.15: the flicker's keys on the real mod (Part B) ----

// The game's multisampled depth (its four samples) read back: R32G32B32A32 at W x H.
std::vector<float> read_samples(Gpu& gpu, ID3D11Texture2D* depth, UINT w, UINT h) {
    static const char kPs[] = R"(
Texture2DMS<float> d : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
float4 PS(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy);
    return float4(d.Load(q, 0), d.Load(q, 1), d.Load(q, 2), d.Load(q, 3));
})";
    std::vector<float> out;
    ComPtr<ID3DBlob> vs, ps;
    if (FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "samples", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr)) ||
        FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "samples", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr)))
        return out;
    ComPtr<ID3D11VertexShader> v;
    ComPtr<ID3D11PixelShader> f;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11Texture2D> t;
    ComPtr<ID3D11RenderTargetView> rtv;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (FAILED(gpu.d->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &v)) ||
        FAILED(gpu.d->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &f)) ||
        FAILED(gpu.d->CreateShaderResourceView(depth, &sd, &srv)) ||
        !gpu.texture(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, D3D11_BIND_RENDER_TARGET, t) ||
        FAILED(gpu.d->CreateRenderTargetView(t.Get(), nullptr, &rtv)))
        return out;
    ID3D11DeviceContext* c = gpu.c;
    ID3D11RenderTargetView* r = rtv.Get();
    c->OMSetRenderTargets(1, &r, nullptr);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    c->RSSetViewports(1, &vp);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(v.Get(), nullptr, 0);
    c->PSSetShader(f.Get(), nullptr, 0);
    ID3D11ShaderResourceView* s = srv.Get();
    c->PSSetShaderResources(0, 1, &s);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    UINT rw = 0, rh = 0;
    return gpu.read<float>(t.Get(), 4, rw, rh);
}

// The GPU measure against its CPU reference on the same synthetic pictures (a beige line the input doesn't have).
void measure_parity(Gpu& gpu) {
    const int w = 96, h = 64;
    std::vector<float> in(static_cast<size_t>(w) * h * 4), out;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* q = &in[(static_cast<size_t>(y) * w + x) * 4];
            q[0] = q[1] = q[2] = y < 40 ? 18.0f : 6.0f;
            q[3] = 1;
        }
    out = in;
    for (int x = 10; x <= 80; ++x) {
        float* q = &out[(static_cast<size_t>(30) * w + x) * 4];
        const float k = 18.0f / (0.2126f * 1.2f + 0.7152f * 1.0f + 0.0722f * 0.55f);
        q[0] = 1.2f * k, q[1] = 1.0f * k, q[2] = 0.55f * k;
    }
    acmod::UmGeometry g;
    g.w = g.inW = w;
    g.h = g.inH = h;
    g.focus[0] = 32, g.focus[1] = 16, g.focus[2] = 32, g.focus[3] = 24;
    const auto make = [&](const std::vector<float>& px, ComPtr<ID3D11Texture2D>& t,
                          ComPtr<ID3D11ShaderResourceView>& v) {
        const D3D11_TEXTURE2D_DESC td = {
            static_cast<UINT>(w), static_cast<UINT>(h),       1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0},
            D3D11_USAGE_DEFAULT,  D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {px.data(), static_cast<UINT>(w * 16), 0};
        return SUCCEEDED(gpu.d->CreateTexture2D(&td, &init, &t)) &&
               SUCCEEDED(gpu.d->CreateShaderResourceView(t.Get(), nullptr, &v));
    };
    ComPtr<ID3D11Texture2D> ti, to, tv;
    ComPtr<ID3D11ShaderResourceView> vi, vo, vv;
    {  // still vectors (the flash's place the frame before: the same pixel)
        const std::vector<float> zero(static_cast<size_t>(w) * h * 2, 0.0f);
        const D3D11_TEXTURE2D_DESC td = {
            static_cast<UINT>(w), static_cast<UINT>(h),       1, 1, DXGI_FORMAT_R32G32_FLOAT, {1, 0},
            D3D11_USAGE_DEFAULT,  D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {zero.data(), static_cast<UINT>(w * 8), 0};
        gpu.d->CreateTexture2D(&td, &init, &tv);
        if (tv) gpu.d->CreateShaderResourceView(tv.Get(), nullptr, &vv);
    }
    acmod::UpMeasureDraw m;
    acmod::UmFrame gpuF, gpuClean;
    bool ok = make(in, ti, vi) && make(out, to, vo) && m.tools(gpu.d);
    const int32_t org[2] = {0, 0}, rect[4] = {0, 0, w, h};
    if (ok) {
        for (int i = 0; i < 40; ++i) m.level(gpu.c, vi.Get(), rect);  // (the level settles at the input's)
        ID3D11Buffer* a = m.measure(gpu.c, 0, vi.Get(), vi.Get(), g, org, vv.Get(), nullptr, org, 1.0f);
        ID3D11Buffer* b = m.measure(gpu.c, 0, vo.Get(), vi.Get(), g, org, vv.Get(), nullptr, org, 1.0f);
        ok = a && b && acmod::UpMeasureDraw::read(gpu.c, a, gpuClean, true) &&
             acmod::UpMeasureDraw::read(gpu.c, b, gpuF, true);
        if (a) a->Release();
        if (b) b->Release();
    }
    const acmod::UmFrame ref =
        acmod::um_measure_ref(out, in, g, gpuF.level > 0 ? gpuF.level : 18.0f, nullptr, nullptr, nullptr, nullptr);
    char what[600];
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate measure: the GPU's foreign_chroma %u (the reference %u), foreign_luma %u (%u), "
                  "overshoot15 %u (%u), lines_h %u (%u), the edge zone's %u (%u), flashes %u (the frame before clean: "
                  "every one); the clean frame %u; the level %.2f -> %s",
                  gpuF.total(acmod::kUmFcS), ref.total(acmod::kUmFcS), gpuF.total(acmod::kUmFlS),
                  ref.total(acmod::kUmFlS), gpuF.total(acmod::kUmO1), ref.total(acmod::kUmO1),
                  gpuF.total(acmod::kUmHTiles), ref.total(acmod::kUmHTiles), gpuF.c[acmod::kUmZEdge][acmod::kUmFcS],
                  ref.c[acmod::kUmZEdge][acmod::kUmFcS], gpuF.total(acmod::kUmFlash), gpuClean.total(acmod::kUmFcS),
                  gpuF.level,
                  ok && gpuF.total(acmod::kUmFcS) == ref.total(acmod::kUmFcS) && ref.total(acmod::kUmFcS) == 71 &&
                          gpuF.total(acmod::kUmFlS) == 0 && gpuF.total(acmod::kUmO1) == 0 &&
                          gpuF.total(acmod::kUmHTiles) == ref.total(acmod::kUmHTiles) &&
                          gpuF.c[acmod::kUmZEdge][acmod::kUmFcS] == ref.c[acmod::kUmZEdge][acmod::kUmFcS] &&
                          gpuF.total(acmod::kUmFlash) == 71 && gpuClean.total(acmod::kUmFcS) == 0
                      ? "PASS"
                      : "CHECK");
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    // 0.9.15, flips on the GPU: a see-through fence steady in the input, solid in the output for one frame of three:
    // the output's flips alone, every tile (the frame before's); the control: the input solid too counts in both.
    const auto fence = [&](bool solid) {
        std::vector<float> px(static_cast<size_t>(w) * h * 4);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float* q = &px[(static_cast<size_t>(y) * w + x) * 4];
                const bool wire = solid || x % 3 == 0 || y % 3 == 0;
                q[0] = wire ? 24.0f : 2.0f, q[1] = wire ? 20.0f : 2.5f, q[2] = wire ? 11.0f : 3.0f;
                q[3] = 1;
            }
        return px;
    };
    ComPtr<ID3D11Texture2D> ts, tl;
    ComPtr<ID3D11ShaderResourceView> vs, vl;
    acmod::UmGeometry fg;
    fg.w = fg.inW = w;
    fg.h = fg.inH = h;
    const int tiles = (w / acmod::kUmFlipTile) * (h / acmod::kUmFlipTile);
    acmod::UmFrame outOnly, both;
    if (ok && make(fence(false), ts, vs) && make(fence(true), tl, vl)) {
        const auto run = [&](ID3D11ShaderResourceView* in1, acmod::UmFrame& f) {
            m.restart();
            ID3D11ShaderResourceView* outs[3] = {vs.Get(), vl.Get(), vs.Get()};
            ID3D11ShaderResourceView* ins[3] = {vs.Get(), in1, vs.Get()};
            for (int i = 0; i < 3; ++i) {
                ID3D11Buffer* st = m.measure(gpu.c, 1, outs[i], ins[i], fg, org, vv.Get(), nullptr, org, 1.0f);
                if (st && i == 2) acmod::UpMeasureDraw::read(gpu.c, st, f, true);
                if (st) st->Release();
            }
        };
        run(vs.Get(), outOnly);
        run(vl.Get(), both);
    }
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate flips: the output solid for a frame: flips in %u out %u of %d tiles (%u still); "
                  "the input solid too (the control): in %u out %u -> %s",
                  outOnly.flips[0], outOnly.flips[1], tiles, outOnly.still, both.flips[0], both.flips[1],
                  outOnly.flips[0] == 0 && outOnly.flips[1] == static_cast<uint32_t>(tiles) &&
                          both.flips[0] == static_cast<uint32_t>(tiles) && both.flips[1] == static_cast<uint32_t>(tiles)
                      ? "PASS"
                      : "CHECK");
    check(std::string(what).find("-> PASS") != std::string::npos, what);
}

// 0.9.16 on WARP: the eye view's measure with its output still bound as the render target (the eye's colour at its
// resolve), the mixed-sample map from a multisampled depth, see-through tiles' flips, episodes, the cycle's marker.
void measure_0916(Gpu& gpu) {
    char what[900];
    const int w = 96, h = 64;
    const auto texture = [&](const std::vector<float>& px, UINT bind, ComPtr<ID3D11Texture2D>& t,
                             ComPtr<ID3D11ShaderResourceView>& v) {
        const D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(w),
                                         static_cast<UINT>(h),
                                         1,
                                         1,
                                         DXGI_FORMAT_R32G32B32A32_FLOAT,
                                         {1, 0},
                                         D3D11_USAGE_DEFAULT,
                                         bind,
                                         0,
                                         0};
        const D3D11_SUBRESOURCE_DATA init = {px.data(), static_cast<UINT>(w * 16), 0};
        return SUCCEEDED(gpu.d->CreateTexture2D(&td, &init, &t)) &&
               SUCCEEDED(gpu.d->CreateShaderResourceView(t.Get(), nullptr, &v));
    };
    std::vector<float> in(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* q = &in[(static_cast<size_t>(y) * w + x) * 4];
            q[0] = q[1] = q[2] = y < 40 ? 18.0f : 6.0f;
            q[3] = 1;
        }
    std::vector<float> lined = in;
    for (int x = 10; x <= 80; ++x) {
        float* q = &lined[(static_cast<size_t>(30) * w + x) * 4];
        const float k = 18.0f / (0.2126f * 1.2f + 0.7152f * 1.0f + 0.0722f * 0.55f);
        q[0] = 1.2f * k, q[1] = 1.0f * k, q[2] = 0.55f * k;
    }
    acmod::UmGeometry eye;  // (the eye view: its focus rectangle inside it)
    eye.w = eye.inW = w;
    eye.h = eye.inH = h;
    eye.focus[0] = 32, eye.focus[1] = 16, eye.focus[2] = 32, eye.focus[3] = 24;
    ComPtr<ID3D11Texture2D> ti, tg, tl;
    ComPtr<ID3D11ShaderResourceView> vi, vg, vl;
    const UINT rt = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    bool ok = texture(in, D3D11_BIND_SHADER_RESOURCE, ti, vi) && texture(in, rt, tg, vg) && texture(lined, rt, tl, vl);
    const int32_t org[2] = {0, 0}, rect[4] = {0, 0, w, h};
    // the output bound as the render target while measured (as the eye's colour is at its resolve)
    const auto measure_bound = [&](acmod::UpMeasureDraw& m, ID3D11Texture2D* outTex, ID3D11ShaderResourceView* outView,
                                   acmod::UmFrame& f) {
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(gpu.d->CreateRenderTargetView(outTex, nullptr, &rtv))) return false;
        ID3D11RenderTargetView* r = rtv.Get();
        gpu.c->OMSetRenderTargets(1, &r, nullptr);
        ID3D11Buffer* st = m.measure(gpu.c, 0, outView, vi.Get(), eye, org, nullptr, nullptr, org, 1.0f);
        ID3D11RenderTargetView* still = nullptr;
        gpu.c->OMGetRenderTargets(1, &still, nullptr);
        const bool kept = still == r;
        if (still) still->Release();
        gpu.c->OMSetRenderTargets(0, nullptr, nullptr);
        const bool read = st && acmod::UpMeasureDraw::read(gpu.c, st, f, true);
        if (st) st->Release();
        return read && kept;
    };
    acmod::UpMeasureDraw m, before;
    before.unbindOutputs = false;  // (0.9.15's dispatch: the control)
    acmod::UmFrame g0, gl, gBefore;
    if (ok && m.tools(gpu.d) && before.tools(gpu.d)) {
        for (int i = 0; i < 40; ++i) {
            m.level(gpu.c, vi.Get(), rect);
            before.level(gpu.c, vi.Get(), rect);
        }
        ok = measure_bound(m, tg.Get(), vg.Get(), g0) && measure_bound(m, tl.Get(), vl.Get(), gl) &&
             measure_bound(before, tg.Get(), vg.Get(), gBefore);
    } else {
        ok = false;
    }
    const acmod::UmFrame ref =
        acmod::um_measure_ref(lined, in, eye, gl.level > 0 ? gl.level : 18.0f, nullptr, nullptr, nullptr, nullptr);
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate measure-eye: the eye view with its output bound as the render target: phase G "
                  "(output = input) foreign_chroma=%u foreign_luma=%u; a beige line %u (the reference %u), the edge "
                  "zone's %u (%u), the target still bound after: %s -> %s",
                  g0.total(acmod::kUmFcS), g0.total(acmod::kUmFlS), gl.total(acmod::kUmFcS), ref.total(acmod::kUmFcS),
                  gl.c[acmod::kUmZEdge][acmod::kUmFcS], ref.c[acmod::kUmZEdge][acmod::kUmFcS], ok ? "yes" : "NO",
                  ok && g0.total(acmod::kUmFcS) + g0.total(acmod::kUmFlS) == 0 &&
                          gl.total(acmod::kUmFcS) == ref.total(acmod::kUmFcS) && ref.total(acmod::kUmFcS) == 71 &&
                          gl.c[acmod::kUmZEdge][acmod::kUmFcS] == ref.c[acmod::kUmZEdge][acmod::kUmFcS]
                      ? "PASS"
                      : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate measure-eye control: 0.9.15's dispatch (the target left bound): phase G reads "
                  "foreign_luma=%u foreign_chroma=%u of %u judged -> %s",
                  gBefore.total(acmod::kUmFlS), gBefore.total(acmod::kUmFcS), gBefore.total(acmod::kUmPixels),
                  gBefore.total(acmod::kUmFlS) > 1000 ? "FAIL as it must" : "CHECK");
    std::printf("    %s\n", what);
    check(gBefore.total(acmod::kUmFlS) > 1000, what);

    // The mixed-sample map from a 4x multisampled depth: the left half a fence (samples alternating 20 m and 120 m),
    // the right half a wall (20 m); depth = a + b / distance (a 1, b -0.1).
    static const char kFill[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
float PS(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    float dist = p.x < 48 ? (s % 2 ? 120.0 : 20.0) : 20.0 + 0.1 * s;
    return 1.0 - 0.1 / dist;
})";
    ComPtr<ID3DBlob> fvs, fps;
    ComPtr<ID3D11VertexShader> fv;
    ComPtr<ID3D11PixelShader> fp;
    ComPtr<ID3D11Texture2D> ms, mixedTex;
    ComPtr<ID3D11RenderTargetView> msRtv, mixedRtv;
    ComPtr<ID3D11ShaderResourceView> msSrv, mixedSrv;
    acmod::FgenDraw fd;
    bool mok = SUCCEEDED(D3DCompile(kFill, sizeof(kFill) - 1, "fill", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &fvs,
                                    nullptr)) &&
               SUCCEEDED(D3DCompile(kFill, sizeof(kFill) - 1, "fill", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &fps,
                                    nullptr)) &&
               SUCCEEDED(gpu.d->CreateVertexShader(fvs->GetBufferPointer(), fvs->GetBufferSize(), nullptr, &fv)) &&
               SUCCEEDED(gpu.d->CreatePixelShader(fps->GetBufferPointer(), fps->GetBufferSize(), nullptr, &fp)) &&
               gpu.texture(w, h, DXGI_FORMAT_R32_FLOAT, 4, rt, ms) &&
               SUCCEEDED(gpu.d->CreateRenderTargetView(ms.Get(), nullptr, &msRtv)) &&
               SUCCEEDED(gpu.d->CreateShaderResourceView(ms.Get(), nullptr, &msSrv)) &&
               gpu.texture(w, h, DXGI_FORMAT_R8_UNORM, 1, rt, mixedTex) &&
               SUCCEEDED(gpu.d->CreateRenderTargetView(mixedTex.Get(), nullptr, &mixedRtv)) &&
               SUCCEEDED(gpu.d->CreateShaderResourceView(mixedTex.Get(), nullptr, &mixedSrv)) && fd.tools(gpu.d);
    std::vector<uint8_t> mixedPx;
    if (mok) {
        ID3D11RenderTargetView* r = msRtv.Get();
        gpu.c->OMSetRenderTargets(1, &r, nullptr);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        gpu.c->RSSetViewports(1, &vp);
        gpu.c->IASetInputLayout(nullptr);
        gpu.c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        gpu.c->VSSetShader(fv.Get(), nullptr, 0);
        gpu.c->PSSetShader(fp.Get(), nullptr, 0);
        gpu.c->Draw(3, 0);
        gpu.c->OMSetRenderTargets(0, nullptr, nullptr);
        mok = fd.mixed_map(gpu.c, msSrv.Get(), mixedRtv.Get(), w, h, 1.0f, -0.1f, acmod::kUmMixedRel);
        UINT rw = 0, rh = 0;
        mixedPx = gpu.read<uint8_t>(mixedTex.Get(), 1, rw, rh);
    }
    int fenceMixed = 0, wallMixed = 0, differ = 0;
    for (int y = 0; y < h && mixedPx.size() == static_cast<size_t>(w) * h; ++y)
        for (int x = 0; x < w; ++x) {
            const bool mx = mixedPx[static_cast<size_t>(y) * w + x] > 127;
            float dd[4];
            for (int k = 0; k < 4; ++k) {
                const float dist = x < 48 ? (k % 2 ? 120.0f : 20.0f) : 20.0f + 0.1f * k;
                dd[k] = 1.0f - 0.1f / dist;
            }
            differ += mx != acmod::um_mixed_ref(dd, 4, 1.0f, -0.1f) ? 1 : 0;
            (x < 48 ? fenceMixed : wallMixed) += mx ? 1 : 0;
        }
    // the fence's tiles see-through: its output solid for a frame of three flips on see-through tiles alone
    const auto fence = [&](bool solid) {
        std::vector<float> px(static_cast<size_t>(w) * h * 4);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float* q = &px[(static_cast<size_t>(y) * w + x) * 4];
                const bool wire = solid || x % 3 == 0 || y % 3 == 0;
                q[0] = wire ? 24.0f : 2.0f, q[1] = wire ? 20.0f : 2.5f, q[2] = wire ? 11.0f : 3.0f;
                q[3] = 1;
            }
        return px;
    };
    ComPtr<ID3D11Texture2D> ts, tsd;
    ComPtr<ID3D11ShaderResourceView> vs, vsd;
    acmod::UmGeometry fg;
    fg.w = fg.inW = w;
    fg.h = fg.inH = h;
    const int tiles = (w / acmod::kUmFlipTile) * (h / acmod::kUmFlipTile), seeTiles = tiles / 2;
    acmod::UmFrame flips;
    acmod::UmFrame epiOut, epiBoth;
    acmod::UpMeasureDraw me;
    if (mok && texture(fence(false), D3D11_BIND_SHADER_RESOURCE, ts, vs) &&
        texture(fence(true), D3D11_BIND_SHADER_RESOURCE, tsd, vsd) && me.tools(gpu.d)) {
        {
            me.restart();
            ID3D11ShaderResourceView* outs[3] = {vs.Get(), vsd.Get(), vs.Get()};
            for (int i = 0; i < 3; ++i) {
                ID3D11Buffer* st =
                    me.measure(gpu.c, 1, outs[i], vs.Get(), fg, org, nullptr, nullptr, org, 1.0f, mixedSrv.Get(), org);
                if (st && i == 2) acmod::UpMeasureDraw::read(gpu.c, st, flips, true);
                if (st) st->Release();
            }
        }
        // episodes: 20 steady frames, 5 solid (the output, or the input too), 10 steady
        const auto episodes = [&](bool inputToo, acmod::UmFrame& sum) {
            me.restart();
            for (int k = 0; k < 35; ++k) {
                const bool on = k >= 20 && k < 25;
                ID3D11Buffer* st =
                    me.measure(gpu.c, 1, on ? vsd.Get() : vs.Get(), on && inputToo ? vsd.Get() : vs.Get(), fg, org,
                               nullptr, nullptr, org, 1.0f, mixedSrv.Get(), org);
                acmod::UmFrame f;
                if (st && acmod::UpMeasureDraw::read(gpu.c, st, f, true))
                    for (int kind = 0; kind < 2; ++kind)
                        for (int see = 0; see < 2; ++see) {
                            sum.epi[kind][see].n += f.epi[kind][see].n;
                            sum.epi[kind][see].hist[2] += f.epi[kind][see].hist[2];
                        }
                if (st) st->Release();
            }
        };
        episodes(false, epiOut);
        episodes(true, epiBoth);
    }
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate see-through: the mixed map's pixels: the fence %d of %d, the wall %d, against the "
                  "reference %d differ; the output solid for a frame: still see-through tiles %u of %u, flips out on "
                  "them %u, on the others %u -> %s",
                  fenceMixed, 48 * h, wallMixed, differ, flips.stillSee, flips.still, flips.flipsSee[1],
                  flips.flips[1] - flips.flipsSee[1],
                  mok && differ == 0 && fenceMixed == 48 * h && wallMixed == 0 &&
                          flips.stillSee == static_cast<uint32_t>(seeTiles) &&
                          flips.flipsSee[1] == static_cast<uint32_t>(seeTiles) &&
                          flips.flips[1] == static_cast<uint32_t>(tiles)
                      ? "PASS"
                      : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    std::snprintf(
        what, sizeof(what),
        "ac_cars_warp gate episodes: the output solid 5 frames: output %u+%u (see-through+other; 4-8 frames "
        "%u+%u), input %u+%u; the input solid too: output %u+%u, input %u+%u -> %s",
        epiOut.epi[1][1].n, epiOut.epi[1][0].n, epiOut.epi[1][1].hist[2], epiOut.epi[1][0].hist[2], epiOut.epi[0][1].n,
        epiOut.epi[0][0].n, epiBoth.epi[1][1].n, epiBoth.epi[1][0].n, epiBoth.epi[0][1].n, epiBoth.epi[0][0].n,
        epiOut.epi[1][1].n == static_cast<uint32_t>(seeTiles) &&
                epiOut.epi[1][0].n == static_cast<uint32_t>(tiles - seeTiles) &&
                epiOut.epi[1][1].hist[2] == static_cast<uint32_t>(seeTiles) && epiOut.epi[0][1].n == 0 &&
                epiOut.epi[0][0].n == 0 && epiBoth.epi[0][1].n + epiBoth.epi[0][0].n == static_cast<uint32_t>(tiles) &&
                epiBoth.epi[1][1].n + epiBoth.epi[1][0].n == static_cast<uint32_t>(tiles)
            ? "PASS"
            : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);

    // The marker: the 3rd phase of the list draws three squares where um_marker says, in each eye; count 0 (the key 0)
    // draws nothing; the measure leaves its rectangle out.
    const int mw = 400, mh = 300;
    int wrong[2] = {}, squares[2] = {};
    bool drawnNone = true;
    acmod::UmMarker mk[2];
    for (int e = 0; e < 2; ++e) {
        mk[e] = acmod::um_marker(e, mw, mh, 3, 35, 35);
        ComPtr<ID3D11Texture2D> t;
        ComPtr<ID3D11RenderTargetView> r;
        if (!gpu.texture(mw, mh, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, rt, t) ||
            FAILED(gpu.d->CreateRenderTargetView(t.Get(), nullptr, &r)))
            continue;
        const FLOAT grey[4] = {0.5f, 0.5f, 0.5f, 1};
        gpu.c->ClearRenderTargetView(r.Get(), grey);
        const bool drew = me.marker(gpu.c, r.Get(), mw, mh, mk[e], 1.0f);
        drawnNone = drawnNone && !me.marker(gpu.c, r.Get(), mw, mh, acmod::um_marker(e, mw, mh, 0, 35, 35), 1.0f);
        UINT rw = 0, rh = 0;
        const std::vector<float> px = gpu.read<float>(t.Get(), 4, rw, rh);
        if (!drew || px.size() != static_cast<size_t>(mw) * mh * 4) {
            wrong[e] = -1;
            continue;
        }
        const int midY = static_cast<int>(mk[e].y0 + mk[e].size / 2);
        for (int y = 0; y < mh; ++y)
            for (int x = 0; x < mw; ++x) {
                const int at = acmod::um_marker_at(mk[e], x, y);
                const float v = px[(static_cast<size_t>(y) * mw + x) * 4];
                wrong[e] += std::fabs(v - (at == 0 ? 0.5f : at == 1 ? 0.0f : 1.0f)) > 1e-4f ? 1 : 0;
                if (y == midY && at == 2 && acmod::um_marker_at(mk[e], x - 1, y) != 2) ++squares[e];
            }
    }
    // the measure on a marked picture: with the marker's rectangle left out nothing foreign; the control without it
    std::vector<float> marked = in;
    const acmod::UmMarker em = acmod::um_marker(0, w, h, 3, 35, 35);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int at = acmod::um_marker_at(em, x, y);
            if (!at) continue;
            float* q = &marked[(static_cast<size_t>(y) * w + x) * 4];
            q[0] = q[1] = q[2] = at == 2 ? 400.0f : 0.0f;
        }
    ComPtr<ID3D11Texture2D> tm;
    ComPtr<ID3D11ShaderResourceView> vm;
    acmod::UmFrame excl, noExcl;
    if (texture(marked, D3D11_BIND_SHADER_RESOURCE, tm, vm)) {
        acmod::UmGeometry ge = eye;
        for (int q = 0; q < 4; ++q) ge.exclude[q] = em.rect[q];
        for (int pass = 0; pass < 2; ++pass) {
            ID3D11Buffer* st =
                m.measure(gpu.c, 0, vm.Get(), vi.Get(), pass ? eye : ge, org, nullptr, nullptr, org, 1.0f);
            if (st) acmod::UpMeasureDraw::read(gpu.c, st, pass ? noExcl : excl, true);
            if (st) st->Release();
        }
    }
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate marker: phase 3 of the list: eye 0 %d squares at %.0f,%.0f, eye 1 %d at %.0f,%.0f "
                  "(%.0f px each), pixels unlike the rule %d / %d; the key 0 draws nothing: %s; the measure with its "
                  "rectangle left out: foreign %u (without: %u) -> %s",
                  squares[0], mk[0].x0, mk[0].y0, squares[1], mk[1].x0, mk[1].y0, mk[0].size, wrong[0], wrong[1],
                  drawnNone ? "yes" : "NO", excl.total(acmod::kUmFcS) + excl.total(acmod::kUmFlS),
                  noExcl.total(acmod::kUmFcS) + noExcl.total(acmod::kUmFlS),
                  squares[0] == 3 && squares[1] == 3 && wrong[0] == 0 && wrong[1] == 0 && drawnNone &&
                          mk[0].x0 > mw / 2 && mk[1].x0 < mw / 2 &&
                          excl.total(acmod::kUmFcS) + excl.total(acmod::kUmFlS) == 0 &&
                          noExcl.total(acmod::kUmFcS) + noExcl.total(acmod::kUmFlS) > 0
                      ? "PASS"
                      : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
}

std::string line_from(const std::string& s, const char* t) {
    const size_t at = s.find(t);
    return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
}

template <class Adapter, class FrameFn>
void part_b(Adapter* a, const SqvfrHost&, ID3D11Device* device, ID3D11DeviceContext*, Gpu& gpu, FrameFn& frame,
            int& sceneFrame, bool& viewsMoved, UINT W, UINT H, const std::wstring& ini) {
    char what[900];
    measure_parity(gpu);
    measure_0916(gpu);
    const auto session = [&](const std::vector<std::pair<const wchar_t*, const wchar_t*>>& keys, int frames,
                             const std::function<void(Game&, int)>& each) {
        for (const auto& kv : keys) WritePrivateProfileStringW(L"mod_ac", kv.first, kv.second, ini.c_str());
        a->views_offered(W, H);
        a->d3d11_session(device);
        Game gm;
        gm.g = &gpu;
        gm.W = W;
        gm.H = H;
        gm.make();
        for (int f = 0; f < frames; ++f) {
            frame(gm);
            if (each) each(gm, f);
        }
        a->session_destroyed();
        for (const auto& kv : keys)  // (the test's own keys put back: ac_upscale 1)
            WritePrivateProfileStringW(L"mod_ac", kv.first, std::wstring(kv.first) == L"ac_upscale" ? L"1" : nullptr,
                                       ini.c_str());
    };
    // ac_upscale_jitter=0: the located FOV untouched every frame while the eyes are still evaluated, with jitter 0, 0.
    {
        const size_t at = log_text().size();
        uint64_t moved = 0, seen = 0;
        const uint64_t e0 = eyeEvals, j0 = eyeEvalsJittered;
        session({{L"ac_upscale_jitter", L"0"}}, 160, [&](Game&, int f) {
            if (f < 20) return;
            ++seen;
            moved += viewsMoved ? 1 : 0;
        });
        const std::string log = log_text().substr(at);
        std::snprintf(
            what, sizeof(what),
            "ac_upscale_jitter=0: the views moved in %llu of %llu frames; the eyes evaluated %llu times, %llu "
            "with a jitter; its line: %s",
            static_cast<unsigned long long>(moved), static_cast<unsigned long long>(seen),
            static_cast<unsigned long long>(eyeEvals - e0), static_cast<unsigned long long>(eyeEvalsJittered - j0),
            line_from(log, "ac upscale: variants").substr(0, 300).c_str());
        check(moved == 0 && seen > 100 && eyeEvals - e0 > 100 && eyeEvalsJittered == j0 &&
                  log.find("jitter OFF (ac_upscale_jitter 0") != std::string::npos,
              what);
    }
    // ac_jitter_always=1 with the upscaler off: the views jittered, nothing evaluated.
    {
        const size_t at = log_text().size();
        uint64_t moved = 0, seen = 0;
        const uint64_t e0 = evaluations;
        session({{L"ac_upscale", L"0"}, {L"ac_jitter_always", L"1"}}, 120, [&](Game&, int f) {
            if (f < 10) return;
            ++seen;
            moved += viewsMoved ? 1 : 0;
        });
        const std::string log = log_text().substr(at);
        std::snprintf(what, sizeof(what),
                      "ac_jitter_always=1, ac_upscale=0: the views moved in %llu of %llu frames, %llu evaluations; its "
                      "line: %s",
                      static_cast<unsigned long long>(moved), static_cast<unsigned long long>(seen),
                      static_cast<unsigned long long>(evaluations - e0),
                      line_from(log, "ac jitter: always").substr(0, 200).c_str());
        check(moved >= seen - seen / 16 && seen > 100 && evaluations == e0 &&
                  log.find("ac jitter: always (ac_jitter_always 1") != std::string::npos,
              what);
    }
    // ac_upscale_depth=2 (the measure on): the depth handed is the nearest of a 3x3 of each pixel's samples, and the
    // vectors come from it: pixels of the 1-pixel ring around a car (sample 0 the wall, the dilated depth the car's) move
    // with the car. The control: the default session (sample 0) leaves that ring at rest.
    const auto ring = [&](Game& gm, uint64_t& ringN, uint64_t& ringMoving, uint64_t& equal, uint64_t& judged,
                          int mode) {
        const std::vector<float> smp = read_samples(gpu, gm.depth.Get(), W, H);
        UINT vw = 0, vh = 0, dw = 0, dh = 0;
        const std::vector<uint16_t> mv =
            upVectors ? gpu.read<uint16_t>(upVectors.Get(), 2, vw, vh) : std::vector<uint16_t>();
        const std::vector<float> dv = upDepth ? gpu.read<float>(upDepth.Get(), 1, dw, dh) : std::vector<float>();
        if (smp.size() != static_cast<size_t>(W) * H * 4 || vw != W || vh != H || dw < W || dh < H) return;
        const auto near4 = [&](int x, int y) {
            const float* s4 = &smp[(static_cast<size_t>(y) * W + x) * 4];
            return std::min(std::min(s4[0], s4[1]), std::min(s4[2], s4[3]));
        };
        for (UINT y = 1; y + 1 < H; ++y)
            for (UINT x = 1; x + 1 < W; ++x) {
                float d = near4(static_cast<int>(x), static_cast<int>(y));
                for (int oy = -1; oy <= 1; ++oy)
                    for (int ox = -1; ox <= 1; ++ox)
                        d = std::min(d, near4(static_cast<int>(x) + ox, static_cast<int>(y) + oy));
                const float s0 = smp[(static_cast<size_t>(y) * W + x) * 4];
                const float handed = dv[static_cast<size_t>(y) * dw + x];
                ++judged;
                equal += (mode == 2 ? handed == d : handed == s0) ? 1 : 0;
                // the ring: sample 0 far (the wall or the ground beyond 30 m), the dilated depth a car's (within 15 m)
                const double a = kFar / (static_cast<double>(kFar) - kNear),
                             b = -static_cast<double>(kNear) * kFar / (kFar - kNear);
                const double distS0 = b / (s0 - a), distD = b / (d - a);
                if (distS0 > 30 && distD < 15) {
                    ++ringN;
                    const size_t i = static_cast<size_t>(y) * W + x;
                    ringMoving += std::hypot(half_to_float(mv[2 * i]), half_to_float(mv[2 * i + 1])) > 0.5 ? 1 : 0;
                }
            }
    };
    for (int mode : {0, 2}) {
        const size_t at = log_text().size();
        uint64_t ringN = 0, ringMoving = 0, equal = 0, judged = 0;
        std::vector<std::pair<const wchar_t*, const wchar_t*>> keys = {{L"ac_upscale_measure", L"1"}};
        if (mode == 2) keys.push_back({L"ac_upscale_depth", L"2"});
        keepView = 1;  // (eye 1 is drawn last: the game's depth holds its samples after the frame)
        bool armed = false;
        session(keys, 230, [&](Game& gm, int f) {
            if (armed && upVectors && upDepth && travel(sceneFrame - 1) != travel(sceneFrame - 2))
                ring(gm, ringN, ringMoving, equal, judged, mode);
            upVectors.Reset();
            upDepth.Reset();
            armed = f >= 150 && f % 10 == 9;  // (the next frame's inputs kept)
            keepVectors = armed;
        });
        keepVectors = false;
        keepView = 0;
        const std::string log = log_text().substr(at);
        const std::string eye = line_from(log, "ac gate dlss-edges: phase=- view=eye0 "),
                          foc = line_from(log, "ac gate dlss-edges: phase=- view=eye0_focus ");
        std::snprintf(
            what, sizeof(what),
            "ac_upscale_depth=%d: the depth handed equal to %s at %llu of %llu pixels; the ring around the cars "
            "%llu pixels, %llu moving with the car (%.0f%%) -> %s; the measure's lines: %s / %s",
            mode, mode == 2 ? "the nearest of a 3x3 of the samples" : "sample 0",
            static_cast<unsigned long long>(equal), static_cast<unsigned long long>(judged),
            static_cast<unsigned long long>(ringN), static_cast<unsigned long long>(ringMoving),
            ringN ? 100.0 * static_cast<double>(ringMoving) / static_cast<double>(ringN) : 0.0,
            mode == 2 ? (ringMoving * 5 >= ringN && ringN > 20 ? "PASS" : "CHECK")
                      : (ringMoving == 0 && ringN > 20 ? "FAIL as it must (sample 0: the ring at rest)" : "CHECK"),
            eye.substr(0, 160).c_str(), foc.substr(0, 120).c_str());
        check(judged > 0 && equal == judged && !eye.empty() && eye.find("frames=0 ") == std::string::npos &&
                  (mode == 2 ? ringMoving * 5 >= ringN && ringN > 20 : ringMoving == 0 && ringN > 20),
              what);
    }
    // The focus mask's hole in the focus view's inputs: as drawn (ac_upscale_mask_inputs=0, the control) its depth is the
    // mask's 0 and its colour unshaded; repaired (the default) neither is left.
    a->qvfr_set_focus_mask(
        true,
        [] {
            simqvfr::FocusArea r;
            r.radius = 0.5f;
            return r;
        }(),
        4);
    std::vector<size_t> holeAt;
    for (int repair : {0, 1}) {
        const size_t at = log_text().size();
        uint64_t zeros = 0, black = 0, checked = 0;
        keepFocus = false;
        focusColour.Reset();
        focusDepth.Reset();
        session({{L"ac_upscale_mask_inputs", repair ? L"1" : L"0"}}, 200, [&](Game&, int f) { keepFocus = f == 180; });
        keepFocus = false;
        const std::string log = log_text().substr(at);
        const std::string rects = line_from(log, "view 2, eye 0's focus view");
        const size_t focusLine = log.find("view 2, eye");
        int x0 = -1, y0 = -1;
        if (focusLine != std::string::npos) {
            const size_t d = log.find("depth at ", focusLine);
            if (d != std::string::npos) sscanf_s(log.c_str() + d, "depth at %d,%d", &x0, &y0);
        }
        UINT dw = 0, dh = 0, cw = 0, ch = 0;
        const std::vector<float> dv = focusDepth ? gpu.read<float>(focusDepth.Get(), 1, dw, dh) : std::vector<float>();
        D3D11_TEXTURE2D_DESC cd = {};
        if (focusColour) focusColour->GetDesc(&cd);
        const std::vector<uint16_t> cv = focusColour && cd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
                                             ? gpu.read<uint16_t>(focusColour.Get(), 4, cw, ch)
                                             : std::vector<uint16_t>();
        if (dw == focusW && dh == focusH) x0 = y0 = 0;  // (the service hands the fake its own copy at the view's size)
        if (x0 >= 0 && !dv.empty() && focusW && focusH)
            for (unsigned y = 0; y < focusH; ++y)
                for (unsigned x = 0; x < focusW; ++x) {
                    const size_t i = static_cast<size_t>(y0 + y) * dw + x0 + x;
                    if (i >= dv.size()) continue;
                    const bool zero = dv[i] == 0.0f;
                    if (!repair && zero) holeAt.push_back(static_cast<size_t>(y) * focusW + x);
                    zeros += zero ? 1 : 0;
                }
        float firstHole[3] = {-1, -1, -1};
        if (!cv.empty() && cw == focusW && !holeAt.empty())
            for (int c = 0; c < 3; ++c) firstHole[c] = half_to_float(cv[holeAt.front() * 4 + c]);
        if (!cv.empty() && cw == focusW)
            for (size_t i : holeAt) {
                ++checked;
                // (the eye's colour there: the fake upscaler's output, its grey 0.25 0.5 0.75)
                const uint16_t* q = &cv[i * 4];
                black += std::fabs(half_to_float(q[0]) - 0.25f) < 0.01f &&
                                 std::fabs(half_to_float(q[1]) - 0.5f) < 0.01f &&
                                 std::fabs(half_to_float(q[2]) - 0.75f) < 0.01f
                             ? 1
                             : 0;
            }
        std::snprintf(
            what, sizeof(what),
            "the mask's hole %s: the focus view's depth handed holds the mask's 0 at %llu texels (the hole "
            "seen as drawn: %zu), its colour the eye's at %llu of %llu of them (the first %.3f %.3f %.3f; the "
            "colour handed %s, %ux%u); %s",
            repair ? "repaired (the default)" : "as drawn (ac_upscale_mask_inputs=0, the control)",
            static_cast<unsigned long long>(zeros), holeAt.size(), static_cast<unsigned long long>(black),
            static_cast<unsigned long long>(checked), firstHole[0], firstHole[1], firstHole[2],
            cd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "FP16" : "of another format: not read", cw, ch,
            rects.substr(0, 200).c_str());
        if (!repair)
            check(zeros > 50 && !cv.empty() && black * 2 < checked, what);
        else
            check(zeros == 0 && !holeAt.empty() && !cv.empty() && black * 20 >= checked * 19, what);
    }
    a->qvfr_set_focus_mask(false, simqvfr::FocusArea(), 0);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const std::wstring ini = temp_path(L"simqvfr-ac-cars-warp-test.ini");
    DeleteFileW(ini.c_str());
    for (const auto& kv : std::vector<std::pair<const wchar_t*, const wchar_t*>>{{L"ac_w2", L"1"},
                                                                                 {L"ac_w3", L"0"},
                                                                                 {L"ac_w4", L"1"},
                                                                                 {L"ac_w5", L"0"},
                                                                                 {L"ac_checks", L"1"},
                                                                                 {L"ac_upscale", L"1"},
                                                                                 {L"ac_framegen", L"1"}})
        WritePrivateProfileStringW(L"mod_ac", kv.first, kv.second, ini.c_str());
    WritePrivateProfileStringW(L"experiment", L"framegen", L"1", ini.c_str());
    WritePrivateProfileStringW(L"dlss", L"on", L"1", ini.c_str());
    SetEnvironmentVariableW(L"SIM_QVFR_INI", ini.c_str());
    up::testing::Fake fake;
    fake.evaluate = fake_evaluate;
    up::testing::use_fake(&fake);
    up::testing::settle_ms(0);
    up::session_ended();
    up::settings_changed(settings(true, 100));
    up::frame_ended();
    const size_t logStart = log_text().size();
    std::wstring path = SQVFR_AC_DLL;
    for (wchar_t& ch : path)
        if (ch == L'/') ch = L'\\';
    std::string why;
    auto a = simqvfr::mod_api::load_mod_dll(path, &::ac::kGame, why, "ac");
    check(a != nullptr, ("Assetto Corsa's mod loads" + (why.empty() ? std::string() : ": " + why)).c_str());
    if (!a) return test_result();
    a->instance_created(ini.c_str(), L"views4");
    simqvfr::games::QvfrStart start;
    start.layout = simqvfr::views4_layout(0.5, 0.35, 0.35);
    start.focusFraction = 0.35;
    start.focusFractionY = 0.35;
    start.ini = ini.c_str();
    check(a->qvfr_start(start), "QVFR started (W2)");
    const UINT W = 400, H = 320;
    a->views_offered(W, H);
    const SqvfrHost& host = simqvfr::mod_api::host_table();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &context)),
          "a WARP device");
    if (!device) return test_result();
    a->d3d11_session(device.Get());
    a->session_destroyed();
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Gpu gpu;
    gpu.d = device.Get();
    gpu.c = context.Get();
    check(gpu.make(), "the game's shaders and buffers");
    const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}},
                                {{0, 0}, {static_cast<int32_t>(W), static_cast<int32_t>(H)}}};
    simqvfr::games::FramegenView last[4];
    bool fresh[4] = {};
    float located[2][4] = {};
    int sceneFrame = 0;
    bool viewsMoved = false;
    // One frame as the layer plays it (as ac_dlss_warp_test's).
    const auto frame = [&](Game& gm) {
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        for (int v = 0; v < 2; ++v) {
            views[v].pose.orientation.w = 1;
            views[v].fov = {std::atan(kEye[v][0]), std::atan(kEye[v][1]), std::atan(kEye[v][2]), std::atan(kEye[v][3])};
        }
        a->qvfr_note_views(views, 2);
        const XrFovf before[2] = {views[0].fov, views[1].fov};
        a->qvfr_jitter_views(views, 2);
        viewsMoved = std::memcmp(&before[0], &views[0].fov, sizeof(XrFovf)) != 0 ||
                     std::memcmp(&before[1], &views[1].fov, sizeof(XrFovf)) != 0;
        for (int v = 0; v < 2; ++v) {
            located[v][0] = std::tan(views[v].fov.angleLeft);
            located[v][1] = std::tan(views[v].fov.angleRight);
            located[v][2] = std::tan(views[v].fov.angleUp);
            located[v][3] = std::tan(views[v].fov.angleDown);
        }
        gm.frame(sceneFrame, located);
        simqvfr::vectors::frame_ended();
        up::frame_ended();
        a->frame_end();
        host.d3d11_hooks_bypass(1);
        simqvfr::Views4Frame r{};
        a->qvfr_take_frame(r);
        ID3D11Texture2D* const eyes[2] = {gm.swap[0][(gm.frames - 1) % 3].Get(), gm.swap[1][(gm.frames - 1) % 3].Get()};
        float u[4][4] = {};
        const bool composed = a->qvfr_views_atlas_rects(eyes, rects, u) != nullptr;
        for (int v = 0; v < 4; ++v) {
            simqvfr::games::FramegenView fv;
            fresh[v] = composed && a->framegen_view(v, fv) && fv.fresh;
            if (fresh[v]) last[v] = fv;
        }
        host.d3d11_hooks_bypass(0);
        ComPtr<ID3D11Query> done;
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        if (SUCCEEDED(gpu.d->CreateQuery(&qd, &done))) {
            gpu.c->End(done.Get());
            BOOL finished = FALSE;
            while (gpu.c->GetData(done.Get(), &finished, sizeof(finished), 0) == S_FALSE) Sleep(0);
        }
        ++sceneFrame;
    };
    char what[900];
    Game game;
    game.g = &gpu;
    game.W = W;
    game.H = H;
    check(game.make(), "the game's targets (made after the rule was armed)");
    // Warm-up and learning: until the learning line says what was learned (the first at scene frame 90), all four views
    // fresh.
    int warm = 0;
    for (; warm < 400; ++warm) {
        frame(game);
        if (warm > 120 && fresh[0] && fresh[1] && fresh[2] && fresh[3] &&
            log_text().find("ac cars: learning 1 (session 2", logStart) != std::string::npos)
            break;
    }
    check(warm < 400, "warmed up: the four views fresh, the first learning said");
    // Frames for the volumes' shaders (made on a thread of their own at the first volumes) and pairs, then a measured
    // frame.
    frame(game);  // (the first frame handing volumes starts their shaders' compile)
    check(simqvfr::vectors::volume_shaders_wait(30000), "the helper's volume shaders made");
    for (int f = 0; f < 30; ++f) frame(game);
    const auto measured = [&](Game& gm, CarCheck& fg, CarCheck& upc, bool& moving) {
        keepVectors = true;
        upVectors.Reset();
        upDepth.Reset();
        const int f = sceneFrame;
        moving = travel(f) != travel(f - 1);
        frame(gm);
        keepVectors = false;
        const float loc0[4] = {located[0][0], located[0][1], located[0][2], located[0][3]};
        if (fresh[0] && last[0].motion && last[0].depth) {
            ComPtr<ID3D11Resource> m, d;
            last[0].motion->GetResource(&m);
            last[0].depth->GetResource(&d);
            UINT w = 0, h = 0, w2 = 0, h2 = 0;
            const std::vector<uint16_t> mv = gpu.read<uint16_t>(m.Get(), 2, w, h);
            const std::vector<float> dv = gpu.read<float>(d.Get(), 1, w2, h2);
            if (w == w2 && h == h2) fg = check_cars(mv, dv, w, h, f, loc0);
        }
        if (upVectors && upDepth) {
            UINT w = 0, h = 0, w2 = 0, h2 = 0;
            const std::vector<uint16_t> mv = gpu.read<uint16_t>(upVectors.Get(), 2, w, h);
            const std::vector<float> dv = gpu.read<float>(upDepth.Get(), 1, w2, h2);
            if (w == w2 && h == h2) upc = check_cars(mv, dv, w, h, f, loc0);
        }
    };
    CarCheck fg, upc;
    bool moving = false;
    for (int tries = 0; tries < 4 && !moving; ++tries) measured(game, fg, upc, moving);
    std::snprintf(
        what, sizeof(what),
        "ac_cars_warp gate objects: frame generation's vectors on the cars: body texels %zu worst %.4f px, "
        "wheel texels %zu worst %.4f px; the upscaler's: body %zu worst %.4f, wheel %zu worst %.4f; the cars' "
        "motion %.2f px a texel; texels off by more than 0.05 px: %zu %s%s -> %s",
        fg.body, fg.worstBody, fg.wheel, fg.worstWheel, upc.body, upc.worstBody, upc.wheel, upc.worstWheel,
        fg.meanMotion, fg.bad, fg.firstBad.c_str(), upc.firstBad.empty() ? "" : "(the upscaler's too)",
        fg.body > 1000 && fg.wheel > 40 && fg.worstBody < 0.05 && fg.worstWheel < 0.05 && upc.body > 1000 &&
                upc.wheel > 40 && upc.worstBody < 0.05 && upc.worstWheel < 0.05 && fg.meanMotion > 1
            ? "PASS"
            : "CHECK");
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    // On for the checks' pairs (every 36 frames), then the session's end: the gate's lines.
    for (int f = 0; f < 300; ++f) frame(game);
    const size_t logMain = log_text().size();
    a->session_destroyed();
    const size_t logGate = log_text().size();
    // The control: ac_cars=0 (a new session): no volume, the world's vectors on the cars.
    WritePrivateProfileStringW(L"mod_ac", L"ac_cars", L"0", ini.c_str());
    a->views_offered(W, H);
    a->d3d11_session(device.Get());
    Game g2;
    g2.g = &gpu;
    g2.W = W;
    g2.H = H;
    check(g2.make(), "ac_cars=0: a fresh game");
    for (int f = 0; f < 160; ++f) frame(g2);
    CarCheck cfg, cup;
    moving = false;
    for (int tries = 0; tries < 4 && !moving; ++tries) measured(g2, cfg, cup, moving);
    std::snprintf(what, sizeof(what),
                  "ac_cars_warp gate objects control: ac_cars=0: frame generation's vectors on the cars worst %.3f px "
                  "(body %zu texels), the upscaler's %.3f px: the world's vectors, wrong by the cars' motion -> %s",
                  std::fmax(cfg.worstBody, cfg.worstWheel), cfg.body, std::fmax(cup.worstBody, cup.worstWheel),
                  cfg.body > 1000 && cfg.worstBody > 1.0 && cup.worstBody > 1.0 ? "FAIL as it must" : "CHECK");
    check(std::string(what).find("FAIL as it must") != std::string::npos, what);
    a->session_destroyed();
    const size_t logOff = log_text().size();
    WritePrivateProfileStringW(L"mod_ac", L"ac_cars", nullptr, ini.c_str());
    part_b(a.get(), host, device.Get(), context.Get(), gpu, frame, sceneFrame, viewsMoved, W, H, ini);

    const std::string all = log_text();
    const std::string log = all.substr(logStart, logMain - logStart), gate = all.substr(logMain, logGate - logMain),
                      off = all.substr(logGate, logOff - logGate);
    for (const char* key :
         {"ac cars", "ac gate fg-objects", "ac fg-vectors map objects row 3", "ac fg-vectors depth objects",
          "vectors: ac: view 0 (frame generation): volumes", "vectors: ac: view 0 (upscaler): volumes"})
        for (size_t p = all.find(key, logStart); p != std::string::npos; p = all.find(key, p + 1))
            std::printf("    %s\n", all.substr(p, std::min<size_t>(all.find('\n', p) - p, 700)).c_str());
    const auto has = [](const std::string& s, const char* t) { return s.find(t) != std::string::npos; };
    const auto line_of = [](const std::string& s, const char* t) {
        const size_t at = s.find(t);
        return at == std::string::npos ? std::string() : s.substr(at, s.find('\n', at) - at);
    };
    const std::string learned = line_of(log, "ac cars: learning 1 (session 2");
    check(learned.find(": 2 cars, 2 models known (2 new), bodies 2 (representative draws), wheels 8 (radius 0.300 m") !=
                  std::string::npos &&
              learned.find("track 1.60 m, wheelbase 2.70 m") != std::string::npos &&
              learned.find("contiguous yes (2 of 2 cars") != std::string::npos &&
              learned.find("cbPerObject at vertex slot 1") != std::string::npos,
          ("the learning: two cars of two models (y up and z up), eight wheels of radius 0.30, the hubs' track and "
           "wheelbase, "
           "contiguous: " +
           learned)
              .c_str());
    // 0.9.15: each model's box from its own meshes (read back by the mod), y up and z up, its wheels from their meshes.
    {
        const std::string m1 = line_of(log, "ac cars: model 1 (group"), m2 = line_of(log, "ac cars: model 2 (group");
        const auto from_meshes = [](const std::string& l) {
            return l.find("body box from its meshes") != std::string::npos &&
                   l.find("from meshes (") != std::string::npos;
        };
        std::string last1, last2;  // (the last line said for each: the reader's results come after the learning)
        for (size_t at = log.find("ac cars: model 1 (group"); at != std::string::npos;
             at = log.find("ac cars: model 1 (group", at + 1))
            last1 = log.substr(at, log.find('\n', at) - at);
        for (size_t at = log.find("ac cars: model 2 (group"); at != std::string::npos;
             at = log.find("ac cars: model 2 (group", at + 1))
            last2 = log.substr(at, log.find('\n', at) - at);
        const bool ups =
            (last1.find("up axis y") != std::string::npos && last2.find("up axis z") != std::string::npos) ||
            (last1.find("up axis z") != std::string::npos && last2.find("up axis y") != std::string::npos);
        check(!m1.empty() && from_meshes(last1) && from_meshes(last2) && ups,
              ("each model's volumes from its own meshes, one y up and one z up: " + last1 + " / " + last2).c_str());
    }
    check(has(log, "ac cars: session verdict (session 2, after learning 1): contiguous yes") &&
              has(log, "wheels with their body as parent"),
          "the session's verdict: contiguous, wheels parented");
    const std::string form = line_of(log, "vectors: ac: view 0 (frame generation): volumes: 10 handed"),
                      upForm = line_of(log, "vectors: ac: view 0 (upscaler): volumes: 10 handed"),
                      probe = line_of(log, "10 in the set, 10 paired (8 through a parent");
    check(form.find("10 handed, ") != std::string::npos && form.find(" skipped (10 matrices)") != std::string::npos &&
              form.find("matrices in a GPU buffer (from byte 0, every 64 bytes, column-major)") != std::string::npos &&
              form.find("by nearest within a group") != std::string::npos && !upForm.empty() && !probe.empty(),
          ("the helper took the volumes in frame generation's and the upscaler's calls (the form, then the late probe: "
           "all ten paired, the wheels through their body): " +
           form + " / " + probe)
              .c_str());
    const std::string summary = line_of(gate, "ac cars: summary (session 2");
    check(summary.find("volumes median 10, wheels with a parent median 8") != std::string::npos &&
              summary.find("calls with volumes: frame generation ") != std::string::npos,
          ("the summary at the session's end: " + summary).c_str());
    const std::string go = line_of(gate, "ac gate fg-objects: "), gc = line_of(gate, "ac gate fg-objects control: ");
    check(go.find("ac gate fg-objects: models=2 cars_seen=2 volumes=10 ") == 0 &&
              go.find("contiguous=yes") != std::string::npos && go.find("-> PASS") != std::string::npos,
          ("fg-objects PASS: " + go).c_str());
    check(gc.find("-> FAIL as it must") != std::string::npos, ("fg-objects control FAIL as it must: " + gc).c_str());
    check(has(gate, "ac fg-vectors map objects row 0:") && has(gate, "ac fg-vectors depth objects"),
          "the object texels' map block");
    check(!has(off, "ac cars: on") && !has(off, "ac cars: learning") && !has(off, "ac gate fg-objects") &&
              !has(off, "): volumes: ") && has(off, "ac cars: off (session 3): ac_cars 0 (ini)"),
          "ac_cars=0: its off line, nothing else of the cars', no volume handed to the helper");
    check(!has(all.substr(logStart), "an exception in"), "no exception in any observer");
    up::testing::use_fake(nullptr);
    DeleteFileW(ini.c_str());
    return test_result();
}
