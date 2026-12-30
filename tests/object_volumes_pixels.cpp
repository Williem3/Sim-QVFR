// [experiment] ace_object_motion through the real d3d12_volumes::apply() on WARP, as pixels: the game's draws (a root-2
// block each: world, prevWorld, bounds) through the service's hooks, our route's frame end (the blocks proven, the
// read-backs, the volumes handed to apply() for both eyes with their offset in one depth atlas), the vectors read back
// and each pixel against its analytic motion (the drawn part's world now and before, the camera now and before).
// Built once per scene (OVP_SCENE): 1 motion of ACE's size, 2 a turning head in our own car, 3 a spinning and steered
// wheel, 4 a formula-like car, a GT and an SUV side by side. Pixels no volume should touch (the road, the sky) are
// checked unchanged. Each gate has a control: the world's vectors as handed (zero here) at the same pixels.
// (recon: ace/object-motion)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "engine/d3d12_multiview.h"
#include "engine/d3d12_volumes.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/msaa_vectors_shader.h"
#include "engine/multiview/object_volumes.h"
#include "engine/multiview/object_volumes_tests.h"
#include "log.h"
#include "test_util.h"

#ifndef OVP_SCENE
#define OVP_SCENE 1
#endif

namespace mv = simqvfr::mv12;
using Microsoft::WRL::ComPtr;

namespace {

void gate(const char* name, bool ok, const std::string& values) {
    char what[800];
    std::snprintf(what, sizeof(what), "object volumes pixels gate %s: %s -> %s", name, values.c_str(),
                  ok ? "PASS" : "CHECK");
    check(ok, what);
}
void control(const char* name, bool failed, const std::string& values) {
    char what[800];
    std::snprintf(what, sizeof(what), "object volumes pixels gate %s control: %s -> %s", name, values.c_str(),
                  failed ? "FAIL as it must" : "CHECK");
    check(failed, what);
}

using M = std::array<double, 16>;  // row vectors, row-major (p' = p x M)
M ident() {
    M m{};
    m[0] = m[5] = m[10] = m[15] = 1;
    return m;
}
M mul(const M& a, const M& b) {
    M r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
    return r;
}
M inv(const M& m) {
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1 : 0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[p][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j) a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = a[r][c];
                for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
            }
    }
    M r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r[i * 4 + j] = a[i][j + 4];
    return r;
}
M trans(double x, double y, double z) {
    M m = ident();
    m[12] = x, m[13] = y, m[14] = z;
    return m;
}
M rot(int axis, double deg) {
    const double r = deg * 3.14159265358979 / 180, c = std::cos(r), s = std::sin(r);
    M m = ident();
    const int a = (axis + 1) % 3, b = (axis + 2) % 3;
    m[a * 4 + a] = c, m[a * 4 + b] = s, m[b * 4 + a] = -s, m[b * 4 + b] = c;
    return m;
}
void xform(const M& m, const double (&p)[3], double w, double (&out)[4]) {
    for (int j = 0; j < 4; ++j) out[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + w * m[12 + j];
}

constexpr int kW = 160, kH = 160;
constexpr double kNear = 0.05;
constexpr double kIpd = 0.064;
struct Part {
    bool cylinder = false;  // the surface: its bounds' box, or a cylinder about its local x inside them
    float lo[3] = {}, hi[3] = {};
    std::function<M(int)> world;
    bool moving = true;
    int kind = 0;
    int car = -1;  // (parts of one car: a pixel of one inside another's box is that car's own overlap)
};
struct Scene {
    const char* name = "";
    bool relative = false;  // the blocks' worlds about the camera of the frame now (ACE's), else absolute
    std::vector<Part> parts;
    std::vector<std::string> kinds;
    std::function<M(int, int)> camera;  // an eye's world (it looks along its +z)
};
M projection() {  // x' = x, y' = y, z' = near, w' = z: 90 degrees, reversed depth
    M p{};
    p[0] = p[5] = 1, p[11] = 1, p[14] = kNear;
    return p;
}
M view_projection(const Scene& s, int f, int eye) {
    return mul(inv(s.camera(f, eye)), projection());
}

double hit_local(const Part& p, const double (&o)[3], const double (&d)[3]) {
    if (!p.cylinder) {
        double t0 = 0, t1 = 1e30;
        for (int k = 0; k < 3; ++k) {
            if (std::fabs(d[k]) < 1e-12) {
                if (o[k] < p.lo[k] || o[k] > p.hi[k]) return -1;
                continue;
            }
            double a = (p.lo[k] - o[k]) / d[k], b = (p.hi[k] - o[k]) / d[k];
            if (a > b) std::swap(a, b);
            t0 = std::max(t0, a), t1 = std::min(t1, b);
        }
        return t0 <= t1 && t0 > 0 ? t0 : -1;
    }
    const double cy = 0.5 * (p.lo[1] + p.hi[1]), cz = 0.5 * (p.lo[2] + p.hi[2]), r = 0.5 * (p.hi[1] - p.lo[1]);
    const double oy = o[1] - cy, oz = o[2] - cz;
    const double A = d[1] * d[1] + d[2] * d[2], B = 2 * (oy * d[1] + oz * d[2]), C = oy * oy + oz * oz - r * r;
    double best = -1;
    if (A > 1e-15) {
        const double disc = B * B - 4 * A * C;
        if (disc >= 0)
            for (double t : {(-B - std::sqrt(disc)) / (2 * A), (-B + std::sqrt(disc)) / (2 * A)})
                if (t > 0 && o[0] + t * d[0] >= p.lo[0] && o[0] + t * d[0] <= p.hi[0] && (best < 0 || t < best))
                    best = t;
    }
    for (double x : {static_cast<double>(p.lo[0]), static_cast<double>(p.hi[0])})
        if (std::fabs(d[0]) > 1e-12) {
            const double t = (x - o[0]) / d[0], y = o[1] + t * d[1] - cy, z = o[2] + t * d[2] - cz;
            if (t > 0 && y * y + z * z <= r * r && (best < 0 || t < best)) best = t;
        }
    return best;
}
int cast(const Scene& s, int f, int eye, int x, int y, double (&point)[3], double& dist) {
    const M cam = s.camera(f, eye);
    const double nx = (x + 0.5) / kW * 2 - 1, ny = 1 - (y + 0.5) / kH * 2;
    const double dl[3] = {nx, ny, 1}, zero[3] = {0, 0, 0};
    double o4[4], d4[4];
    xform(cam, zero, 1, o4), xform(cam, dl, 0, d4);
    int best = -1;
    dist = 1e30;
    for (size_t i = 0; i < s.parts.size(); ++i) {
        const M wi = inv(s.parts[i].world(f));
        const double o[3] = {o4[0], o4[1], o4[2]}, d[3] = {d4[0], d4[1], d4[2]};
        double ol[4], dl2[4];
        xform(wi, o, 1, ol), xform(wi, d, 0, dl2);
        const double oo[3] = {ol[0], ol[1], ol[2]}, dd[3] = {dl2[0], dl2[1], dl2[2]};
        const double t = hit_local(s.parts[i], oo, dd);
        if (t > 0 && t < dist) dist = t, best = static_cast<int>(i);
    }
    if (best >= 0)
        for (int k = 0; k < 3; ++k) point[k] = o4[k] + dist * d4[k];
    return best;
}
void expected(const Scene& s, int f, int eye, int i, const double (&p)[3], int x, int y, double& ex, double& ey) {
    double q[4], b[4], c[4];
    xform(inv(s.parts[i].world(f)), p, 1, q);
    const double ql[3] = {q[0], q[1], q[2]};
    xform(s.parts[i].world(f - 1), ql, 1, b);
    const double pb[3] = {b[0], b[1], b[2]};
    xform(view_projection(s, f - 1, eye), pb, 1, c);
    const double px = (c[0] / c[3] + 1) * 0.5 * kW, py = (1 - c[1] / c[3]) * 0.5 * kH;
    ex = px - (x + 0.5), ey = py - (y + 0.5);
}

constexpr char kVs[] = R"(
cbuffer FrameRows : register(b0) { float4 a; };
cbuffer PassRows : register(b1) { float4 b; };
cbuffer ObjectRows : register(b2) { float4x4 world; float4x4 prevWorld; };
float4 main(uint id : SV_VertexID) : SV_Position { return mul(float4(id, 0, 0, 1), world) * 0 + a * 0 + b * 0; })";
constexpr char kPs[] = R"(
float4 main() : SV_Target { return 0; })";

struct Gpu {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> al, ourAl;
    ComPtr<ID3D12GraphicsCommandList> l, ours;
    ComPtr<ID3D12Fence> fence, routeFence;
    uint64_t value = 0, routeValue = 0;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> up, ib, rows, depth, zeros, back;
    ComPtr<ID3D12Resource> motion[2], keep[2], word, wordUp;
    uint8_t* mapped = nullptr;
    uint64_t* words = nullptr;  // (the route's proof words: written each frame, copied into `word` as the route's rest)
    void wait() {
        q->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) Sleep(1);
    }
};
constexpr UINT64 kBlocksAt = 0, kRowsAt = 2ull << 20, kDepthAt = 3ull << 20, kWorldAt = 3584ull << 10,
                 kUpBytes = 4ull << 20;
constexpr float kWorldPx = 7;  // (the camera's vectors handed: a constant, so a pixel a volume left shows it)
int beforeControl = 0;  // (the relative scene's controls: the frame before's view with the camera's step out or twice)
int unprovenEyes = 0;   // (the route's proof word per eye, bit e: 1 the eye's frame not proven, a camera cut)

bool buffer(ID3D12Device* d, D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES st,
            ComPtr<ID3D12Resource>& out) {
    const D3D12_HEAP_PROPERTIES hp{type};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    return SUCCEEDED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&out)));
}
bool texture(ID3D12Device* d, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st,
             ComPtr<ID3D12Resource>& out) {
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    w, h, 1, 1, f, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
    return SUCCEEDED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, st, nullptr, IID_PPV_ARGS(&out)));
}

bool make(Gpu& g) {
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev))))
        return false;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q));
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.al));
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.ourAl));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.al.Get(), nullptr, IID_PPV_ARGS(&g.l));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.ourAl.Get(), nullptr, IID_PPV_ARGS(&g.ours));
    g.l->Close(), g.ours->Close();
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.routeFence));
    if (!mv::session(g.dev.Get(), g.q.Get())) return std::puts("     no session"), false;
    D3D12_ROOT_PARAMETER p[3] = {};
    for (UINT i = 0; i < 3; ++i) p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, p[i].Descriptor = {i, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, err, vs, ps;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root))) ||
        FAILED(D3DCompile(kVs, sizeof(kVs) - 1, "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err)))
        return std::puts("     root signature or shaders"), false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.root.Get();
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.SampleDesc.Count = 1;
    if (FAILED(g.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g.pso))))
        return std::puts("     the pipeline"), false;
    ID3D12Device* d = g.dev.Get();
    const D3D12_RESOURCE_FLAGS rtUav =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto nonPixel = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (!buffer(d, D3D12_HEAP_TYPE_UPLOAD, kUpBytes, D3D12_RESOURCE_STATE_GENERIC_READ, g.up) ||
        !buffer(d, D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ, g.ib) ||
        !buffer(d, D3D12_HEAP_TYPE_DEFAULT, mv::kMvvRowsBufferBytes + 512, D3D12_RESOURCE_STATE_COMMON, g.rows) ||
        !buffer(d, D3D12_HEAP_TYPE_READBACK, 2ull * kW * kH * 4, D3D12_RESOURCE_STATE_COPY_DEST, g.back) ||
        !texture(d, 2 * kW, kH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, nonPixel, g.depth) ||
        !texture(d, kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_SOURCE,
                 g.zeros) ||
        !texture(d, kW, kH, DXGI_FORMAT_R16G16_FLOAT, rtUav, nonPixel, g.motion[0]) ||
        !texture(d, kW, kH, DXGI_FORMAT_R16G16_FLOAT, rtUav, nonPixel, g.motion[1]) ||
        !texture(d, kW, kH, DXGI_FORMAT_R16G16_FLOAT, rtUav, D3D12_RESOURCE_STATE_COMMON, g.keep[0]) ||
        !texture(d, kW, kH, DXGI_FORMAT_R16G16_FLOAT, rtUav, D3D12_RESOURCE_STATE_COMMON, g.keep[1]) ||
        !buffer(d, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ, g.wordUp) ||
        !buffer(d, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_SOURCE, g.word))
        return std::puts("     the buffers"), false;
    g.up->Map(0, nullptr, reinterpret_cast<void**>(&g.mapped));
    g.wordUp->Map(0, nullptr, reinterpret_cast<void**>(&g.words));
    {  // (the camera's vectors as the route hands them: here a constant 7, 7 px, so a volume's own shows)
        uint16_t* h = reinterpret_cast<uint16_t*>(g.mapped + kWorldAt);
        for (int i = 0; i < kW * kH * 2; ++i) h[i] = 0x4700;  // (7.0 in half floats)
        ComPtr<ID3D12CommandAllocator> a;
        ComPtr<ID3D12GraphicsCommandList> l;
        g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {g.zeros.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
        l->ResourceBarrier(1, &x);
        D3D12_TEXTURE_COPY_LOCATION dst{g.zeros.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, src{};
        src.pResource = g.up.Get(), src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = {kWorldAt, {DXGI_FORMAT_R16G16_FLOAT, kW, kH, 1, kW * 4}};
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        l->ResourceBarrier(1, &x);
        l->Close();
        ID3D12CommandList* ls[] = {l.Get()};
        g.q->ExecuteCommandLists(1, ls);
        g.wait();
    }
    uint8_t* m = nullptr;
    g.ib->Map(0, nullptr, reinterpret_cast<void**>(&m));
    const uint16_t idx[3] = {0, 1, 2};
    std::memcpy(m, idx, sizeof(idx));
    g.ib->Unmap(0, nullptr);
    return true;
}

struct Draw {
    float now[16], before[16], lo[3], hi[3];
};
// The fillers that let the route prove itself (moving draws far behind, static ones), then the scene's parts.
std::vector<Draw> draws_of(const Scene& s, int f) {
    std::vector<Draw> out;
    const auto put = [&](const M& now, const M& before, const float* lo, const float* hi) {
        Draw d;
        for (int i = 0; i < 16; ++i) d.now[i] = static_cast<float>(now[i]), d.before[i] = static_cast<float>(before[i]);
        std::memcpy(d.lo, lo, sizeof(d.lo)), std::memcpy(d.hi, hi, sizeof(d.hi));
        out.push_back(d);
    };
    const float flo[3] = {-1, 0, -2}, fhi[3] = {1, 1, 2};
    const double back = -500;  // (far behind every camera: the cameras drive along +z from 0)
    for (int i = 0; i < 20; ++i)
        put(trans(10.0 * i + 0.7 * f, 0, back - 5.0 * i), trans(10.0 * i + 0.7 * (f - 1), 0, back - 5.0 * i), flo, fhi);
    for (int i = 0; i < 40; ++i) put(trans(7.0 * i, 3, -900.0 - 9 * i), trans(7.0 * i, 3, -900.0 - 9 * i), flo, fhi);
    for (const Part& p : s.parts) put(p.world(f), p.world(f - 1), p.lo, p.hi);
    if (s.relative) {  // (every block about the camera now: the eyes' middle, as ACE's single origin is taken to be)
        const M c0 = s.camera(f, 0), c1 = s.camera(f, 1);
        const M toNow = trans(-0.5 * (c0[12] + c1[12]), -0.5 * (c0[13] + c1[13]), -0.5 * (c0[14] + c1[14]));
        for (Draw& d : out) {
            M n, bf;
            for (int i = 0; i < 16; ++i) n[i] = d.now[i], bf[i] = d.before[i];
            n = mul(n, toNow), bf = mul(bf, toNow);
            for (int i = 0; i < 16; ++i) d.now[i] = static_cast<float>(n[i]), d.before[i] = static_cast<float>(bf[i]);
        }
    }
    return out;
}
void write_rows(Gpu& g, const Scene& s, int f) {
    std::vector<float> rows((mv::kMvvRowsBufferBytes + 512) / 4, 0.0f);
    for (int eye = 0; eye < 2; ++eye) {
        const M vp = view_projection(s, f, eye), iv = inv(vp), before = view_projection(s, f - 1, eye);
        for (int parity = 0; parity < 2; ++parity) {
            float* r = rows.data() + (eye * 2 + parity) * mv::kMvvSlotBytes / 4 + 4;
            r[0] = static_cast<float>(eye * kW), r[1] = 0;  // (the viewport row: the eye's place in the atlas)
            for (int i = 0; i < 16; ++i)
                r[12 + i] = static_cast<float>(iv[i]), r[28 + i] = static_cast<float>(vp[i]),
                       r[44 + i] = static_cast<float>(before[i]);
            // (T(the camera), as the rows pass writes it: the inverse block's third row over its w)
            float* t = rows.data() + (mv::kMvvCameraAt + (eye * 2 + parity) * 64) / 4;
            t[0] = t[5] = t[10] = t[15] = 1;
            for (int k = 0; k < 3; ++k) t[12 + k] = static_cast<float>(iv[8 + k] / iv[11]);
            // (the controls' views for the frame before: the camera then (the step left out), and now plus the step
            // (the step in twice), past the buffer's own end)
            const M ivb = inv(before);
            for (int c = 0; c < 2; ++c) {
                float* u = rows.data() + (mv::kMvvRowsBufferBytes + (c * 4 + eye * 2 + parity) * 64) / 4;
                u[0] = u[5] = u[10] = u[15] = 1;
                for (int k = 0; k < 3; ++k) {
                    const double now = iv[8 + k] / iv[11], then = ivb[8 + k] / ivb[11];
                    u[12 + k] = static_cast<float>(c == 0 ? then : 2 * now - then);
                }
            }
        }
    }
    std::memcpy(g.mapped + kRowsAt, rows.data(), rows.size() * 4);
}
void write_depth(Gpu& g, const Scene& s, int f) {
    float* d = reinterpret_cast<float*>(g.mapped + kDepthAt);
    for (int eye = 0; eye < 2; ++eye)
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                double p[3], t;
                const int i = cast(s, f, eye, x, y, p, t);
                double view = 0;
                if (i >= 0) {
                    double v[4];
                    xform(inv(s.camera(f, eye)), p, 1, v);
                    view = v[2];
                }
                d[y * 2 * kW + eye * kW + x] = i >= 0 && view > kNear ? static_cast<float>(kNear / view) : 0.0f;
            }
}

void frame(Gpu& g, const Scene& s, int f) {
    const std::vector<Draw> ds = draws_of(s, f);
    const UINT64 base = kBlocksAt + static_cast<UINT64>(f % 2) * 512 * 256;
    for (size_t i = 0; i < ds.size(); ++i) {
        float* b = reinterpret_cast<float*>(g.mapped + base + i * 256);
        std::memset(b, 0, 256);
        std::memcpy(b, ds[i].now, 64), std::memcpy(b + 16, ds[i].before, 64);
        const uint32_t id = 100 + static_cast<uint32_t>(i);
        std::memcpy(b + 32, &id, 4);
        std::memcpy(b + 40, ds[i].lo, 12), std::memcpy(b + 44, ds[i].hi, 12);
    }
    g.al->Reset();
    g.l->Reset(g.al.Get(), nullptr);
    g.l->SetGraphicsRootSignature(g.root.Get());
    g.l->SetPipelineState(g.pso.Get());
    g.l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_INDEX_BUFFER_VIEW iv{g.ib->GetGPUVirtualAddress(), 6, DXGI_FORMAT_R16_UINT};
    g.l->IASetIndexBuffer(&iv);
    const D3D12_GPU_VIRTUAL_ADDRESS va = g.up->GetGPUVirtualAddress();
    g.l->SetGraphicsRootConstantBufferView(0, va + kRowsAt + 32768);
    g.l->SetGraphicsRootConstantBufferView(1, va + kRowsAt + 32768);
    for (size_t i = 0; i < ds.size(); ++i) {
        g.l->SetGraphicsRootConstantBufferView(2, va + base + i * 256);
        g.l->DrawIndexedInstanced(3, 2, 0, static_cast<INT>(i), 0);
    }
    g.l->Close();
    ID3D12CommandList* lists[] = {g.l.Get()};
    g.q->ExecuteCommandLists(1, lists);
    // The frame's end as msaa_vectors_frame runs it (the rows and depth the resolve's, here uploaded; each eye's
    // vectors the camera pass's, here zero).
    const uint32_t now = static_cast<uint32_t>(mv::impl::frames.load() + 1);
    mv::impl::vol_frame(now, true);
    write_rows(g, s, f), write_depth(g, s, f);
    g.ourAl->Reset();
    g.ours->Reset(g.ourAl.Get(), nullptr);
    D3D12_RESOURCE_BARRIER x[4] = {};
    x[0].Transition = {g.depth.Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_COPY_DEST};
    x[1].Transition = {g.rows.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    x[2].Transition = {g.motion[0].Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_COPY_DEST};
    x[3].Transition = {g.motion[1].Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_COPY_DEST};
    g.ours->ResourceBarrier(4, x);
    D3D12_TEXTURE_COPY_LOCATION dst{g.depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, src{};
    src.pResource = g.up.Get(), src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = {kDepthAt, {DXGI_FORMAT_R32_FLOAT, 2 * kW, kH, 1, 2 * kW * 4}};
    g.ours->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    g.ours->CopyBufferRegion(g.rows.Get(), 0, g.up.Get(), kRowsAt, mv::kMvvRowsBufferBytes + 512);
    for (int e = 0; e < 2; ++e) g.ours->CopyResource(g.motion[e].Get(), g.zeros.Get());
    {  // (the route's proof words, in the proof buffer's own rest there: COPY_SOURCE, so the barrier branch runs)
        for (int e = 0; e < 2; ++e) g.words[e] = (unprovenEyes >> e) & 1;
        D3D12_RESOURCE_BARRIER w{};
        w.Transition = {g.word.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
        g.ours->ResourceBarrier(1, &w);
        g.ours->CopyBufferRegion(g.word.Get(), 0, g.wordUp.Get(), 0, 16);
        std::swap(w.Transition.StateBefore, w.Transition.StateAfter);
        g.ours->ResourceBarrier(1, &w);
    }
    for (D3D12_RESOURCE_BARRIER& b : x) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g.ours->ResourceBarrier(4, x);
    for (int e = 0; e < 2; ++e) {
        mv::impl::VolCall c;
        c.list = g.ours.Get(), c.eye = e, c.now = now, c.motion = g.motion[e].Get(), c.depth = g.depth.Get();
        c.rows = g.rows.Get();
        c.rect[2] = kW, c.rect[3] = kH;
        c.terms[0] = 0, c.terms[1] = kNear;
        const uint32_t slotAt = (static_cast<uint32_t>(e) * 2 + (now & 1)) * mv::kMvvSlotBytes + 16;
        c.nowOffset = slotAt + 16 * 7, c.beforeOffset = slotAt + 16 * 11, c.identityOffset = mv::kMvvIdentityAt;
        c.cameraOffset = mv::kMvvCameraAt + (static_cast<uint32_t>(e) * 2 + (now & 1)) * 64;
        if (beforeControl)  // (1 the step left out, 2 the step in twice)
            c.cameraBeforeOffset =
                mv::kMvvRowsBufferBytes + ((beforeControl - 1) * 4 + static_cast<uint32_t>(e) * 2 + (now & 1)) * 64;
        c.fence = g.routeFence.Get(), c.fenceValue = g.routeValue + 1;
        mv::impl::vol_keep(g.ours.Get(), g.motion[e].Get(), g.keep[e].Get());
        mv::impl::vol_apply(c);
        mv::impl::vol_put_back(g.ours.Get(), g.motion[e].Get(), g.keep[e].Get(), g.word.Get(), 8ull * e,
                               D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    mv::impl::vol_after(g.ours.Get(), now, g.rows.Get(), mv::kMvvRowsBytes, 3, 0, 0, 0);
    g.ours->Close();
    ID3D12CommandList* ours[] = {g.ours.Get()};
    g.q->ExecuteCommandLists(1, ours);
    g.q->Signal(g.routeFence.Get(), ++g.routeValue);
    mv::impl::vol_submitted(g.q.Get(), now);
    g.wait();
    simqvfr::d3d12_volumes::frame_ended();  // (the core's xrEndFrame: the volumes' lifetimes and late probe count it)
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
}

float half_to_float(uint16_t v) {
    const uint32_t s = (v >> 15) & 1, e = (v >> 10) & 31, m = v & 1023;
    const float f = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                           : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -f : f;
}
std::vector<float> read_motion(Gpu& g, int eye) {
    g.ourAl->Reset();
    g.ours->Reset(g.ourAl.Get(), nullptr);
    D3D12_RESOURCE_BARRIER x{};
    x.Transition = {g.motion[eye].Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.ours->ResourceBarrier(1, &x);
    D3D12_TEXTURE_COPY_LOCATION src{g.motion[eye].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, dst{};
    dst.pResource = g.back.Get(), dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {0, {DXGI_FORMAT_R16G16_FLOAT, kW, kH, 1, kW * 4}};
    g.ours->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    g.ours->ResourceBarrier(1, &x);
    g.ours->Close();
    ID3D12CommandList* l[] = {g.ours.Get()};
    g.q->ExecuteCommandLists(1, l);
    g.wait();
    std::vector<float> out(static_cast<size_t>(kW) * kH * 2);
    uint16_t* h = nullptr;
    g.back->Map(0, nullptr, reinterpret_cast<void**>(&h));
    for (size_t i = 0; i < out.size(); ++i) out[i] = half_to_float(h[i]);
    g.back->Unmap(0, nullptr);
    return out;
}

struct Stats {
    std::vector<double> err;
    double largest = 0;
    double worldOff = 0;  // (the camera's vectors as handed, against the expected)
    uint32_t pixels = 0, still = 0, stillChanged = 0, bad = 0;
};
double quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))];
}
double run(Gpu& g, const Scene& s, int& f, int frames, double tolP99, double tolMax, bool judge = true) {
    double worstAll = 0;
    for (int k = 0; k < frames; ++k) frame(g, s, f++);
    const int at = f - 1;
    const mv::VolumesTestCounts c = mv::object_volumes_counts_for_tests();
    std::vector<Stats> per(s.kinds.size());
    int printed[2][8] = {};
    Stats still;
    uint32_t below = 0, belowChanged = 0, overlapPx = 0;
    for (int eye = 0; eye < 2; ++eye) {
        const std::vector<float> got = read_motion(g, eye);
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                double p[3], t;
                const int i = cast(s, at, eye, x, y, p, t);
                const float* v = &got[(static_cast<size_t>(y) * kW + x) * 2];
                if (i < 0 || !s.parts[i].moving) {
                    ++still.still, still.stillChanged += v[0] != kWorldPx || v[1] != kWorldPx ? 1 : 0;
                    continue;
                }
                {  // (below the volume's floor cut: left to the world's vectors, as handed)
                    double q[4];
                    xform(inv(s.parts[i].world(at)), p, 1, q);
                    if (q[1] < s.parts[i].lo[1] + mv::kObjFloorCut + 0.01) {  // (the cut's band, 1 cm of float)
                        ++below, belowChanged += v[0] != kWorldPx || v[1] != kWorldPx ? 1 : 0;
                        continue;
                    }
                }
                bool overlap = false;  // (inside another part's bounds of the same car: the smaller one's motion)
                for (size_t j = 0; j < s.parts.size() && !overlap; ++j) {
                    if (j == static_cast<size_t>(i) || s.parts[j].car < 0 || s.parts[j].car != s.parts[i].car) continue;
                    double q[4];
                    xform(inv(s.parts[j].world(at)), p, 1, q);
                    overlap = q[0] >= s.parts[j].lo[0] - 0.03 && q[0] <= s.parts[j].hi[0] + 0.03 &&
                              q[1] >= s.parts[j].lo[1] - 0.03 && q[1] <= s.parts[j].hi[1] + 0.03 &&
                              q[2] >= s.parts[j].lo[2] - 0.03 && q[2] <= s.parts[j].hi[2] + 0.03;
                }
                if (overlap) {
                    ++overlapPx;
                    continue;
                }
                double ex, ey;
                expected(s, at, eye, i, p, x, y, ex, ey);
                Stats& st = per[s.parts[i].kind];
                if (!printed[eye][s.parts[i].kind]++)  // (a sample a kind and eye: what was drawn)
                    std::printf("%s, %s, eye %d, pixel %d,%d: got %.3f %.3f, expected %.3f %.3f\n", s.name,
                                s.kinds[s.parts[i].kind].c_str(), eye, x, y, v[0], v[1], ex, ey);
                st.err.push_back(std::hypot(v[0] - ex, v[1] - ey));
                if (st.err.back() > 1 && st.bad++ < 3) {  // (a few of the pixels off: where on the part)
                    double q[4];
                    xform(inv(s.parts[i].world(at)), p, 1, q);
                    std::printf(
                        "   off: eye %d pixel %d,%d at %.3f %.3f %.3f in the part (bounds %.2f..%.2f %.2f..%.2f "
                        "%.2f..%.2f): got %.2f %.2f, expected %.2f %.2f\n",
                        eye, x, y, q[0], q[1], q[2], s.parts[i].lo[0], s.parts[i].hi[0], s.parts[i].lo[1],
                        s.parts[i].hi[1], s.parts[i].lo[2], s.parts[i].hi[2], v[0], v[1], ex, ey);
                }
                st.largest = std::max(st.largest, std::hypot(ex, ey));
                st.worldOff = std::max(st.worldOff, std::hypot(kWorldPx - ex, kWorldPx - ey));
                ++st.pixels;
            }
    }
    char line[500];
    std::snprintf(line, sizeof(line), "%s: %u volume calls drawn, proven %s, the last call's volumes %u", s.name,
                  c.drawn, c.proven ? "yes" : "no", c.picked);
    std::puts(line);
    for (size_t k = 0; k < per.size(); ++k) {
        const Stats& st = per[k];
        if (!st.pixels) {  // (every pixel of it inside another part's bounds of its car, or out of view)
            std::printf("%s, %s: no pixel judged (inside another part's bounds of its car, or not in view)\n", s.name,
                        s.kinds[k].c_str());
            continue;
        }
        const double p99 = quantile(st.err, 0.99), mx = quantile(st.err, 1.0);
        worstAll = std::max(worstAll, p99);
        if (!judge) continue;
        std::snprintf(line, sizeof(line),
                      "%s, %s: %u pixels (both eyes), error p99 %.3f px, worst %.3f px (motion up to %.1f px)", s.name,
                      s.kinds[k].c_str(), st.pixels, p99, mx, st.largest);
        gate(s.kinds[k].c_str(), st.pixels > 0 && p99 <= tolP99 && mx <= tolMax, line);
        control(s.kinds[k].c_str(), st.worldOff > tolMax,
                std::string(s.name) + ", " + s.kinds[k] + ": the camera's vectors as handed (7, 7) are off by up to " +
                    std::to_string(st.worldOff) + " px");
    }
    std::snprintf(
        line, sizeof(line),
        "%s: pixels of the road, the sky and static things: %u, changed by a volume %u; car pixels below "
        "the %.0f cm floor cut (left to the world's vectors) %u, changed %u; pixels of one part inside another "
        "part's bounds of the same car (not judged) %u",
        s.name, still.still, still.stillChanged, 100 * mv::kObjFloorCut, below, belowChanged, overlapPx);
    if (judge) gate("untouched", still.still > 0 && still.stillChanged * 1000 <= still.still, line);
    return worstAll;
}

const float kBodyLo[3] = {-1, 0, -2.3f}, kBodyHi[3] = {1, 1.3f, 2.3f};
Part box(const float* lo, const float* hi, std::function<M(int)> world, int kind, bool moving = true) {
    Part p;
    std::memcpy(p.lo, lo, sizeof(p.lo)), std::memcpy(p.hi, hi, sizeof(p.hi));
    p.world = std::move(world), p.kind = kind, p.moving = moving;
    return p;
}
Part wheel(float r, float w, std::function<M(int)> world, int kind) {
    const float lo[3] = {-w, -r, -r}, hi[3] = {w, r, r};
    Part p = box(lo, hi, std::move(world), kind);
    p.cylinder = true;
    return p;
}
Part road() {
    const float lo[3] = {-60, -0.05f, -100}, hi[3] = {60, 0, 2000};
    return box(lo, hi, [](int) { return ident(); }, 0, false);
}
std::function<M(int, int)> driving_camera(double speed, double height) {
    return [=](int f, int eye) { return trans((eye ? 0.5 : -0.5) * kIpd, height, speed * f); };
}

Scene motion_scene() {  // 1: a car crossing 8 m ahead, 3 m a frame (about 30 px at 160 px), two eyes
    Scene s;
    s.name = "motion of ACE's size";
    s.kinds = {"a car crossing 8 m ahead"};
    s.camera = driving_camera(0.5, 1.1);
    s.parts.push_back(road());
    s.parts.push_back(box(
        kBodyLo, kBodyHi,
        [](int f) { return mul(trans(-3.0 + 3.0 * (f % 2), 0, 0), trans(0, 0, 0.5 * f + 10.3)); },  // (wraps)
        0));
    return s;
}
Scene head_scene() {  // 2: our own car, a turning head; dash, steering wheel, bonnet, mirror housing
    Scene s;
    s.name = "a turning head in our own car";
    s.kinds = {"dash", "steering wheel", "bonnet", "mirror housing"};
    const auto car = [](int f) { return mul(rot(1, 0.4 * f), trans(0, 0, 1.0 * f)); };
    const auto head = [](int f) { return 12.0 * std::sin(0.25 * f); };  // (up to 3 degrees a frame)
    s.camera = [=](int f, int eye) {
        return mul(mul(mul(trans((eye ? 0.5 : -0.5) * kIpd, 0, 0), rot(1, head(f))), trans(0, 1.1, 0)), car(f));
    };
    s.parts.push_back(road());
    const float dlo[3] = {-0.7f, -0.12f, -0.15f}, dhi[3] = {0.7f, 0.12f, 0.15f};
    s.parts.push_back(box(dlo, dhi, [=](int f) { return mul(trans(0, 0.78, 0.7), car(f)); }, 0));
    s.parts.push_back(
        wheel(0.18f, 0.02f, [=](int f) { return mul(mul(rot(1, 90), trans(0, 0.95, 0.38)), car(f)); }, 1));
    const float blo[3] = {-0.9f, -0.04f, -0.8f}, bhi[3] = {0.9f, 0.04f, 0.8f};
    s.parts.push_back(box(blo, bhi, [=](int f) { return mul(trans(0, 0.72, 1.9), car(f)); }, 2));
    const float mlo[3] = {-0.09f, -0.05f, -0.06f}, mhi[3] = {0.09f, 0.05f, 0.06f};
    s.parts.push_back(box(mlo, mhi, [=](int f) { return mul(trans(0.45, 1.02, 0.65), car(f)); }, 3));
    return s;
}
Scene wheel_scene() {  // 3: a wheel facing us, spinning 30 degrees a frame and steered back and forth
    Scene s;
    s.name = "a spinning, steered wheel";
    s.kinds = {"the wheel"};
    s.camera = driving_camera(0.5, 0.4);
    s.parts.push_back(road());
    s.parts.push_back(wheel(
        0.33f, 0.15f,
        [](int f) {
            return mul(mul(mul(rot(0, -30.0 * f), rot(1, 90 + 12 * std::sin(0.3 * f))), trans(0.6, 0.33, 0)),
                       trans(0, 0, 0.5 * f + 2.5));
        },
        0));
    return s;
}
int carCount = 0;
void add_car(Scene& s, int type, double x, double z, double gain, int kind) {
    const size_t first = s.parts.size();
    struct Tag {
        Scene& s;
        size_t first;
        int id;
        ~Tag() {
            for (size_t i = first; i < s.parts.size(); ++i) s.parts[i].car = id;
        }
    } tag{s, first, carCount++};
    const auto at = [=](int f) { return trans(x, 0, z + (0.5 + gain) * f); };
    const auto spin = [=](double px, double py, double pz, double r) {
        return [=](int f) {
            return mul(rot(0, -(0.5 + gain) / r * 57.2958 * f), trans(x + px, py, z + pz + (0.5 + gain) * f));
        };
    };
    const auto add = [&](const float* lo, const float* hi) { s.parts.push_back(box(lo, hi, at, kind)); };
    if (type == 0) {  // (formula-like: nose, tub, sidepods, wings, halo, open wheels)
        const float nlo[3] = {-0.15f, 0.1f, 0.7f}, nhi[3] = {0.15f, 0.4f, 2.5f};
        const float tlo[3] = {-0.4f, 0.05f, -0.8f}, thi[3] = {0.4f, 0.75f, 0.8f};
        const float plo[3] = {-0.7f, 0.03f, -2.4f}, phi[3] = {0.7f, 0.57f, -0.4f};
        const float fwlo[3] = {-0.9f, 0.05f, 2.35f}, fwhi[3] = {0.9f, 0.15f, 2.85f};
        const float rwlo[3] = {-0.5f, 0.83f, -2.6f}, rwhi[3] = {0.5f, 1.07f, -2.2f};
        const float hlo[3] = {-0.3f, 0.8f, -0.1f}, hhi[3] = {0.3f, 0.9f, 0.6f};
        add(nlo, nhi), add(tlo, thi), add(plo, phi), add(fwlo, fwhi), add(rwlo, rwhi), add(hlo, hhi);
        for (double sx : {-0.8, 0.8})
            for (double sz : {-1.6, 1.6}) s.parts.push_back(wheel(0.33f, 0.15f, spin(sx, 0.33, sz, 0.33), kind + 1));
    } else if (type == 1) {  // (GT: body, big wing, splitter, mirror housings, wheels)
        const float glo[3] = {-1.0f, 0.05f, -2.3f}, ghi[3] = {1.0f, 1.25f, 2.3f};
        const float wlo[3] = {-0.9f, 1.3f, -2.3f}, whi[3] = {0.9f, 1.4f, -1.9f};
        const float slo[3] = {-0.9f, 0.04f, 2.2f}, shi[3] = {0.9f, 0.08f, 2.4f};
        const float mlo[3] = {-1.13f, 0.95f, 0.74f}, mhi[3] = {-0.97f, 1.05f, 0.86f};
        const float nlo[3] = {0.97f, 0.95f, 0.74f}, nhi[3] = {1.13f, 1.05f, 0.86f};
        add(glo, ghi), add(wlo, whi), add(slo, shi), add(mlo, mhi), add(nlo, nhi);
        for (double sx : {-0.85, 0.85})
            for (double sz : {-1.35, 1.35}) s.parts.push_back(wheel(0.34f, 0.17f, spin(sx, 0.34, sz, 0.34), kind + 1));
    } else {  // (SUV: a tall body over 0.4 m clearance, wheels)
        const float ulo[3] = {-1.0f, 0.4f, -2.4f}, uhi[3] = {1.0f, 1.8f, 2.4f};
        add(ulo, uhi);
        for (double sx : {-0.85, 0.85})
            for (double sz : {-1.45, 1.45}) s.parts.push_back(wheel(0.4f, 0.13f, spin(sx, 0.4, sz, 0.4), kind + 1));
    }
}
// 5: ACE's worlds (about the camera of the frame now): a car at our speed 6 m ahead (vectors near zero), a car
// crossing, a static box (the world's vectors kept).
Scene relative_scene() {
    Scene s;
    s.name = "worlds about the camera now";
    s.relative = true;
    s.kinds = {"a car at our speed", "a car crossing"};
    s.camera = driving_camera(0.5, 1.1);
    s.parts.push_back(road());
    s.parts.push_back(box(kBodyLo, kBodyHi, [](int f) { return trans(1.5, 0, 0.5 * f + 8.3); }, 0));
    s.parts.push_back(box(
        kBodyLo, kBodyHi, [](int f) { return mul(trans(-2.4 + 0.8 * (f % 6), 0, 0), trans(0, 0, 0.5 * f + 14.3)); },
        1));
    const float slo[3] = {-0.5f, 0, -0.5f}, shi[3] = {0.5f, 1, 0.5f};
    s.parts.push_back(box(slo, shi, [](int) { return trans(-3, 0, 30); }, 0, false));
    return s;
}
Scene cars_scene() {  // 4: formula, GT and SUV side by side near, three more far ahead
    Scene s;
    s.name = "formula, GT and SUV side by side";
    s.kinds = {"formula body and wings",
               "formula wheels",
               "GT body, wing, splitter, mirrors",
               "GT wheels",
               "SUV body",
               "SUV wheels"};
    s.camera = driving_camera(0.5, 1.0);
    s.parts.push_back(road());
    add_car(s, 0, 0, 9, 0.05, 0), add_car(s, 1, 2.6, 11, 0.03, 2), add_car(s, 2, -2.7, 13, 0.08, 4);
    add_car(s, 0, -2, 35, 0.1, 0), add_car(s, 1, 1, 40, 0.06, 2), add_car(s, 2, 3, 46, 0.02, 4);
    return s;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    mv::Options o;
    o.eyeW = o.eyeH = 64;
    o.stages = mv::kStagePost;
    o.liveEyes = true;
    if (!mv::early(o)) return check(false, "object volumes pixels: the service's hooks on"), test_result();
    Gpu g;
    if (!make(g)) return check(false, "object volumes pixels: WARP, the session, the buffers"), test_result();
    simqvfr::d3d12_volumes::shaders_wait(60000);
    mv::impl::mvvResolveSeen.store(true);         // (the MSAA route's resolve recorded: ACE's)
    mv::object_volumes_any_pass_for_tests(true);  // (these draws bind no eye room)
    mv::set_object_motion(true);
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
    int f = 10;
#if OVP_SCENE == 1
    run(g, motion_scene(), f, 16, 0.25, 1.5);
#elif OVP_SCENE == 2
    run(g, head_scene(), f, 16, 0.25, 1.5);
#elif OVP_SCENE == 3
    run(g, wheel_scene(), f, 16, 0.25, 1.5);
#elif OVP_SCENE == 4
    run(g, cars_scene(), f, 16, 0.25, 1.5);
#else
    {
        const Scene s = relative_scene();
        run(g, s, f, 16, 0.25, 1.5);
        // Controls: the frame before's view with the camera's step left out, and with it in twice: both must fail.
        const char* names[] = {"", "the camera's step left out", "the camera's step in twice"};
        for (int c = 1; c <= 2; ++c) {
            beforeControl = c;
            const double p99 = run(g, s, f, 2, 0.25, 1.5, false);
            control(
                "camera_step", p99 > 1.0,
                std::string(s.name) + ", " + names[c] + ": the worst part's p99 error " + std::to_string(p99) + " px");
        }
        beforeControl = 0;
        // A camera cut (the route's proof word 1): the eye keeps the camera's vectors, not one pixel of a volume;
        // only eye 1 cut: eye 0 keeps its volumes. Control: no cut, the volumes there.
        const auto changed = [&](int eye) {
            const std::vector<float> m = read_motion(g, eye);
            int n = 0;
            for (float v : m) n += std::fabs(v - kWorldPx) > 0.01f;
            return n;
        };
        unprovenEyes = 3;
        run(g, s, f, 2, 0.25, 1.5, false);
        const int both0 = changed(0), both1 = changed(1);
        unprovenEyes = 2;
        run(g, s, f, 2, 0.25, 1.5, false);
        const int one0 = changed(0), one1 = changed(1);
        unprovenEyes = 0;
        run(g, s, f, 2, 0.25, 1.5, false);
        const int none0 = changed(0);
        gate("camera_cut", both0 == 0 && both1 == 0 && one0 > 0 && one1 == 0,
             "pixels off the camera's vectors: both eyes cut " + std::to_string(both0) + ", " + std::to_string(both1) +
                 "; eye 1 cut " + std::to_string(one0) + ", " + std::to_string(one1));
        control("camera_cut", !(none0 == 0),
                "no cut: eye 0's pixels off the camera's vectors " + std::to_string(none0));
        // After a cut the meshes' places and the camera are forgotten: no volumes until a frame from after it is
        // read back, then volumes again.
        mv::impl::vol_cut(static_cast<uint32_t>(mv::impl::frames.load()));
        int after[4] = {};
        for (int k = 0; k < 4; ++k) run(g, s, f, 1, 0.25, 1.5, false), after[k] = changed(0);
        gate("after_cut", after[0] == 0 && after[3] > 0,
             "eye 0's pixels off the camera's vectors in the frames after a cut: " + std::to_string(after[0]) + ", " +
                 std::to_string(after[1]) + ", " + std::to_string(after[2]) + ", " + std::to_string(after[3]));
        // The volumes' two per-view lines through the real apply and its late probe over real seconds, the move limit
        // following the measured frame time (changing nearly every frame): the first lines and then at most one of
        // each a view a second. Control: the limit's changes, each of which the rule before logged.
        {
            const size_t mark = read_text(simqvfr::log_file()).size();
            const auto t0 = std::chrono::steady_clock::now();
            int frames = 0, limitChanges = 0;
            float lastLimit = -1;
            double secs = 0;
            while ((secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()) < 3.0) {
                // (the frame time as a game's at 80-100 fps, a little different each frame)
                mv::object_volumes_frame_seconds_for_tests(1.0f / (80.0f + static_cast<float>(frames % 21)));
                run(g, s, f, 1, 0.25, 1.5, false);
                ++frames;
                const float lim = mv::object_volumes_counts_for_tests().moveLimit;
                char a[32], b2[32];
                std::snprintf(a, sizeof(a), "%.3g", lim), std::snprintf(b2, sizeof(b2), "%.3g", lastLimit);
                if (std::strcmp(a, b2) != 0) ++limitChanges;
                lastLimit = lim;
            }
            mv::object_volumes_frame_seconds_for_tests(0);
            const std::string log = read_text(simqvfr::log_file()).substr(mark);
            const auto count = [&](const char* text) {
                int c = 0;
                for (size_t at = 0; (at = log.find(text, at)) != std::string::npos; at += std::strlen(text)) ++c;
                return c;
            };
            const int formLines = count("): volumes: "), lateLines = count("): volumes (read back ");
            const std::string whole = read_text(simqvfr::log_file());
            const bool firstSeen = whole.find("): volumes: ") != std::string::npos &&
                                   whole.find("): volumes (read back ") != std::string::npos;
            const uint32_t handed = mv::object_volumes_counts_for_tests().taken;
            const int cap = 2 * (static_cast<int>(secs) + 2);  // (two views, one a second each, the first lines)
            gate("volume_lines", frames >= 20 && formLines <= cap && lateLines <= cap && firstSeen && handed > 0,
                 std::string(firstSeen ? "both lines logged when the volumes began; " : "a first line MISSING; ") +
                     std::to_string(handed) + " volumes taken by apply so far; " + std::to_string(frames) +
                     " frames in " + std::to_string(secs) + " s: the volumes line " + std::to_string(formLines) +
                     " times, the late line " + std::to_string(lateLines) + " (at most " + std::to_string(cap) + ")");
            control("volume_lines", limitChanges > cap,
                    "the move limit's text changed " + std::to_string(limitChanges) +
                        " times (the rule before logged each)");
        }
    }
#endif
    mv::set_object_motion(false);
    simqvfr::log_process_ending();
    return test_result();
}
