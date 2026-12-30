// Offline check of [experiment] ace_object_motion_log (engine/multiview/logic_object_motion.h, object_motion.cpp):
// the rules on synthetic blocks (the layout recognised or refused, prevWorld the frame before's or stale, empty or a
// frame late, the space, the groups), and the recorder through the service's own hooks on WARP: draws with a root-2
// block in an upload buffer, two consecutive frames copied and read back, the verdicts as the log has them; the
// per-draw CPU time with the recorder off, on and armed. Each rung prints its verdict line and a control.
// (recon: ace/object-motion)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <chrono>
#include <tuple>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "engine/d3d12_multiview.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/logic_object_motion.h"
#include "engine/vectors_volumes.h"
#include "engine/multiview/object_motion_tests.h"
#include "engine/multiview/object_volumes.h"
#include "engine/multiview/object_volumes_tests.h"
#include "engine/multiview/msaa_vectors_shader.h"
#include "log.h"
#include "test_util.h"

namespace mv = simqvfr::mv12;
using Microsoft::WRL::ComPtr;

namespace {

void gate(const char* name, bool ok, const std::string& values) {
    char what[700];
    std::snprintf(what, sizeof(what), "object motion gate %s: %s -> %s", name, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, what);
}
void control(const char* name, bool failed, const std::string& values) {
    char what[700];
    std::snprintf(what, sizeof(what), "object motion gate %s control: %s -> %s", name, values.c_str(),
                  failed ? "FAIL as it must" : "CHECK");
    check(failed, what);
}

// A block as the census describes it: world and prevWorld stored as rows (translation at 12-14), id, bounds.
struct Obj {
    float x = 0, y = 0, z = 0, yaw = 0;  // place and turn (radians about y)
    float lo[3] = {-1, 0, -2.3f}, hi[3] = {1, 1.3f, 2.3f};
    uint32_t id = 0;
};
void put_matrix(float* m, const Obj& o) {
    const float c = std::cos(o.yaw), s = std::sin(o.yaw);
    const float r[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, o.x, o.y, o.z, 1};
    std::memcpy(m, r, sizeof(r));
}
mv::ObjDraw draw_of(const Obj& now, const Obj& before, bool prevZero = false) {
    mv::ObjDraw d;
    put_matrix(d.f, now);
    if (!prevZero) put_matrix(d.f + 16, before);
    std::memcpy(d.f + 32, &now.id, 4);
    for (int k = 0; k < 3; ++k) d.f[40 + k] = now.lo[k], d.f[44 + k] = now.hi[k];
    d.indices = 3000 + now.id, d.instances = 2, d.vs = 7, d.ps = 9;
    d.landed = true;
    return d;
}

// A scene of `n` objects, the first `moving` of them driving at `speed` a frame; frame f.
Obj scene_obj(int i, int f, int moving, float speed) {
    Obj o;
    o.id = 100 + static_cast<uint32_t>(i);
    o.x = 10.0f * static_cast<float>(i % 7), o.z = 12.0f * static_cast<float>(i / 7);
    if (i < moving) o.z += speed * static_cast<float>(f), o.yaw = 0.01f * static_cast<float>(f);
    if (i % 5 == 4)
        o.lo[0] = -0.33f, o.hi[0] = 0.33f, o.lo[1] = -0.33f, o.hi[1] = 0.33f, o.lo[2] = -0.12f,
        o.hi[2] = 0.12f;  // (a wheel's size)
    return o;
}
std::vector<mv::ObjDraw> scene(int f, int n, int moving, float speed, int lateBy = 1, bool zeroPrev = false,
                               bool stale = false) {
    std::vector<mv::ObjDraw> v;
    for (int i = 0; i < n; ++i) {
        const Obj now = scene_obj(i, f, moving, speed), before = scene_obj(i, f - lateBy, moving, speed);
        v.push_back(draw_of(now, stale ? now : before, zeroPrev));
    }
    return v;
}

// The recorder's objects: a formula-like car, a GT with a big wing and a tall SUV side by side, the SUV's box
// overlapping the GT's; each part its own moving matrix with its own bounds (no size decides anything).
struct Part {
    float x, y, z, lo[3], hi[3];
    uint32_t bones = 0;
};
void add_car(std::vector<mv::ObjDraw>& out, float cx, const Part* parts, int n, uint32_t& id) {
    for (int i = 0; i < n; ++i) {
        Obj now, before;
        now.x = cx + parts[i].x, now.y = parts[i].y, now.z = 20 + parts[i].z;
        before = now, before.z -= 1.3f;  // (60 m/s at 45 frames a second)
        for (int k = 0; k < 3; ++k)
            now.lo[k] = before.lo[k] = parts[i].lo[k], now.hi[k] = before.hi[k] = parts[i].hi[k];
        now.id = before.id = id++;
        mv::ObjDraw d = draw_of(now, before);
        if (parts[i].bones) std::memcpy(d.f + 35, &parts[i].bones, 4);
        out.push_back(d);
    }
}
void cars() {
    const Part formula[] = {
        {0, 0, 0, {-0.7f, 0, -2.5f}, {0.7f, 0.9f, 2.5f}},                      // body (tub, sidepods)
        {0.8f, 0.33f, 1.6f, {-0.15f, -0.33f, -0.33f}, {0.15f, 0.33f, 0.33f}},  // open wheels, outside the tub
        {-0.8f, 0.33f, 1.6f, {-0.15f, -0.33f, -0.33f}, {0.15f, 0.33f, 0.33f}},
        {0.8f, 0.36f, -1.6f, {-0.2f, -0.36f, -0.36f}, {0.2f, 0.36f, 0.36f}},
        {-0.8f, 0.36f, -1.6f, {-0.2f, -0.36f, -0.36f}, {0.2f, 0.36f, 0.36f}},
        {0.5f, 0.3f, 1.6f, {-0.3f, -0.03f, -0.1f}, {0.3f, 0.03f, 0.1f}},  // suspension arms
        {-0.5f, 0.3f, 1.6f, {-0.3f, -0.03f, -0.1f}, {0.3f, 0.03f, 0.1f}},
        {0, 0.1f, 2.6f, {-0.9f, -0.05f, -0.3f}, {0.9f, 0.05f, 0.3f}},          // front wing
        {0, 0.9f, -2.4f, {-0.5f, -0.1f, -0.2f}, {0.5f, 0.1f, 0.2f}},           // rear wing
        {0, 0.8f, 0.2f, {-0.3f, -0.1f, -0.4f}, {0.3f, 0.1f, 0.4f}},            // halo
        {0.45f, 0.7f, 0.6f, {-0.06f, -0.04f, -0.03f}, {0.06f, 0.04f, 0.03f}},  // mirrors
        {-0.45f, 0.7f, 0.6f, {-0.06f, -0.04f, -0.03f}, {0.06f, 0.04f, 0.03f}},
        {0, 0.6f, 0, {-0.25f, -0.3f, -0.5f}, {0.25f, 0.3f, 0.5f}, 40},  // driver (skinned)
    };
    const Part gt[] = {
        {0, 0, 0, {-1.0f, 0, -2.3f}, {1.0f, 1.25f, 2.3f}},  // body
        {0.8f, 0.34f, 1.35f, {-0.17f, -0.34f, -0.34f}, {0.17f, 0.34f, 0.34f}},
        {-0.8f, 0.34f, 1.35f, {-0.17f, -0.34f, -0.34f}, {0.17f, 0.34f, 0.34f}},
        {0.8f, 0.34f, -1.35f, {-0.17f, -0.34f, -0.34f}, {0.17f, 0.34f, 0.34f}},
        {-0.8f, 0.34f, -1.35f, {-0.17f, -0.34f, -0.34f}, {0.17f, 0.34f, 0.34f}},
        {0, 1.3f, -2.1f, {-0.9f, -0.05f, -0.2f}, {0.9f, 0.05f, 0.2f}},       // big wing
        {0, 0.05f, 2.3f, {-0.9f, -0.02f, -0.1f}, {0.9f, 0.02f, 0.1f}},       // splitter
        {0, 0.2f, -2.25f, {-0.7f, -0.1f, -0.15f}, {0.7f, 0.1f, 0.15f}},      // diffuser
        {1.0f, 0.95f, 0.8f, {-0.1f, -0.05f, -0.05f}, {0.1f, 0.05f, 0.05f}},  // mirror housings
        {-1.0f, 0.95f, 0.8f, {-0.1f, -0.05f, -0.05f}, {0.1f, 0.05f, 0.05f}},
    };
    const Part suv[] = {
        {0, 0, 0, {-1.0f, 0.2f, -2.4f}, {1.0f, 1.8f, 2.4f}},  // body (0.2 m ground clearance)
        {0.85f, 0.4f, 1.45f, {-0.13f, -0.4f, -0.4f}, {0.13f, 0.4f, 0.4f}},
        {-0.85f, 0.4f, 1.45f, {-0.13f, -0.4f, -0.4f}, {0.13f, 0.4f, 0.4f}},
        {0.85f, 0.4f, -1.45f, {-0.13f, -0.4f, -0.4f}, {0.13f, 0.4f, 0.4f}},
        {-0.85f, 0.4f, -1.45f, {-0.13f, -0.4f, -0.4f}, {0.13f, 0.4f, 0.4f}},
    };
    const auto run = [&](float grow, uint32_t (&parts)[3], uint32_t& objects, uint32_t& skinned) {
        std::vector<mv::ObjDraw> d;
        uint32_t id = 500;
        add_car(d, 0, formula, 13, id);
        add_car(d, 2.5f, gt, 10, id);
        add_car(d, 4.6f, suv, 5, id);  // (0.1 m apart: their grown boxes and the GT's mirror overlap the SUV's)
        const std::vector<mv::ObjGroup> g = mv::obj_groups(d);
        const std::vector<mv::ObjCar> c = mv::obj_cars(g, grow);
        objects = static_cast<uint32_t>(c.size()), skinned = 0;
        for (int k = 0; k < 3; ++k) parts[k] = 0;
        for (const mv::ObjCar& x : c) {
            const float px = g[x.body].world.m[3][0];
            const int which = px < 1.2f ? 0 : px < 3.55f ? 1 : 2;
            parts[which] += x.parts, skinned += x.bones;
        }
    };
    uint32_t parts[3], objects = 0, skinned = 0;
    run(0.3f, parts, objects, skinned);
    gate("objects", objects == 3 && parts[0] == 13 && parts[1] == 10 && parts[2] == 5 && skinned == 1,
         "a formula-like car, a GT, an SUV beside it (their grown boxes overlapping): objects " +
             std::to_string(objects) + ", parts " + std::to_string(parts[0]) + "/13, " + std::to_string(parts[1]) +
             "/10, " + std::to_string(parts[2]) + "/5, skinned " + std::to_string(skinned));
    run(0.0f, parts, objects, skinned);  // (no margin: the open wheels outside the tub start objects of their own)
    control("objects", objects != 3,
            "boxes not grown: objects " + std::to_string(objects) + " (the open wheels alone)");
}

void logic() {
    // The layout: recognised; control: the blocks shifted by one row (world where the census says prevWorld ends).
    const std::vector<mv::ObjDraw> a = scene(10, 40, 8, 1.5f), b = scene(11, 40, 8, 1.5f);
    const mv::ObjLayout l = mv::obj_layout(b);
    const char* why = mv::obj_layout_refusal(l);
    std::vector<mv::ObjDraw> shifted = b;
    for (mv::ObjDraw& d : shifted) std::memmove(d.f, d.f + 4, sizeof(float) * 44);
    const char* whyShifted = mv::obj_layout_refusal(mv::obj_layout(shifted));
    gate("layout", !why,
         "40 blocks: rows " + std::to_string(l.rows) + " bounds " + std::to_string(l.bounds) + " -> " +
             (why ? why : "recognised"));
    control("layout", whyShifted != nullptr,
            std::string("the blocks shifted by a row: ") + (whyShifted ? whyShifted : "recognised"));
    // prevWorld: the frame before's; controls: stale (its own world), empty (zeros), a frame late.
    const mv::ObjPrevVerdict v = mv::obj_prev_verdict(a, b);
    const mv::ObjPrevVerdict vs = mv::obj_prev_verdict(a, scene(11, 40, 8, 1.5f, 1, false, true));
    const mv::ObjPrevVerdict vz = mv::obj_prev_verdict(a, scene(11, 40, 8, 1.5f, 1, true));
    const mv::ObjPrevVerdict vl = mv::obj_prev_verdict(a, scene(11, 40, 8, 1.5f, 2));
    const bool right = v.movingMatched == 8 && v.movingPrevIsBefore == 8 && v.matched == 40;
    gate("prev_world", right,
         "matched " + std::to_string(v.matched) + ", moving " + std::to_string(v.movingMatched) +
             " of which prevWorld == the frame before's world " + std::to_string(v.movingPrevIsBefore));
    control("prev_world", vs.movingPrevIsBefore == 0 && vz.movingPrevIsBefore == 0 && vl.movingPrevIsBefore == 0,
            "stale " + std::to_string(vs.movingPrevIsBefore) + " (own " + std::to_string(vs.prevIsOwn) + "), empty " +
                std::to_string(vz.movingPrevIsBefore) + " (zero " + std::to_string(vz.zero) + "), a frame late " +
                std::to_string(vl.movingPrevIsBefore) + " of 8 taken as the frame before's");
    // The space: static objects keep their world (absolute); control: all moved by the camera's step.
    const mv::ObjSpace s = mv::obj_space(a, b);
    std::vector<mv::ObjDraw> a2 = a, b2 = b;
    for (mv::ObjDraw& d : b2) d.f[12] += 0.8f, d.f[16 + 12] += 0.8f;  // (camera-relative: the frame's step in both)
    const mv::ObjSpace s2 = mv::obj_space(a2, b2);
    gate("space", s.statics == 32 && s.same == 32,
         "static " + std::to_string(s.statics) + ", the same world " + std::to_string(s.same));
    control("space", s2.shifted == 32 && std::fabs(s2.shift[0] - 0.8f) < 1e-4f,
            "camera-relative worlds: shifted " + std::to_string(s2.shifted) + " by " + std::to_string(s2.shift[0]));
    // Groups: the moving objects by matrix, a car body and a wheel by size.
    const std::vector<mv::ObjGroup> g = mv::obj_groups(b);
    int bodies = 0, wheels = 0;
    for (const mv::ObjGroup& x : g) {
        bodies += std::strcmp(x.kind, "a car body") == 0 ? 1 : 0;
        wheels += std::strcmp(x.kind, "a wheel") == 0 ? 1 : 0;
    }
    gate("groups", g.size() == 8 && bodies == 7 && wheels == 1,
         std::to_string(g.size()) + " moving groups: car bodies " + std::to_string(bodies) + ", wheels " +
             std::to_string(wheels));
    std::vector<mv::ObjDraw> big = b;  // (the same motion, each block 10 m a side: neither a body nor a wheel)
    for (mv::ObjDraw& d : big)
        for (int k = 0; k < 3; ++k) d.f[40 + k] = -5, d.f[44 + k] = 5;
    int named = 0;
    for (const mv::ObjGroup& x : mv::obj_groups(big)) named += std::strcmp(x.kind, "other") != 0 ? 1 : 0;
    control("groups", named == 0, "10 m blocks named a body or a wheel: " + std::to_string(named));
    cars();
}

// ---------------------------------------------------------------- the recorder on WARP, through the hooks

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
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> up, ib, rt;
    ComPtr<ID3D12DescriptorHeap> rtv;
    ComPtr<ID3D12CommandAllocator> bundleAl;
    ComPtr<ID3D12GraphicsCommandList> bundle;
    uint8_t* mapped = nullptr;
    void wait() {
        q->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) Sleep(1);
    }
};

bool make(Gpu& g) {
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev))))
        return false;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q));
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.al));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.al.Get(), nullptr, IID_PPV_ARGS(&g.l));
    g.l->Close();
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    if (!mv::session(g.dev.Get(), g.q.Get())) return std::puts("     no session"), false;
    D3D12_ROOT_PARAMETER p[3] = {};
    for (UINT i = 0; i < 3; ++i) p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, p[i].Descriptor = {i, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, err, vs, ps;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root))) ||
        FAILED(D3DCompile(kVs, sizeof(kVs) - 1, "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(D3DCompile(kPs, sizeof(kPs) - 1, "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, &err)))
        return std::printf("     root signature or shaders: %s\n",
                           err ? static_cast<const char*>(err->GetBufferPointer()) : "?"),
               false;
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
    if (const HRESULT hr = g.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g.pso)); FAILED(hr))
        return std::printf("     the pipeline: 0x%08lx\n", static_cast<unsigned long>(hr)), false;
    // ACE's per-frame upload chunk: 256 B a draw (both parities of a frame pair apart), and a 3-index buffer.
    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    const auto buffer = [&](UINT64 bytes, ComPtr<ID3D12Resource>& out) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    bytes,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
        return SUCCEEDED(g.dev->CreateCommittedResource(
            &upload, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)));
    };
    if (!buffer(4ull << 20, g.up) || !buffer(64, g.ib)) return std::puts("     the buffers"), false;
    g.up->Map(0, nullptr, reinterpret_cast<void**>(&g.mapped));
    uint8_t* m = nullptr;
    g.ib->Map(0, nullptr, reinterpret_cast<void**>(&m));
    const uint16_t idx[3] = {0, 1, 2};
    std::memcpy(m, idx, sizeof(idx));
    g.ib->Unmap(0, nullptr);
    // (a target for the render pass's draws, a bundle's allocator)
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 16,
                                 16,
                                 1,
                                 1,
                                 DXGI_FORMAT_R8G8B8A8_UNORM,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&g.rt))) ||
        FAILED(g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtv))) ||
        FAILED(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&g.bundleAl))))
        return std::puts("     the render pass's target, the bundle's allocator"), false;
    g.dev->CreateRenderTargetView(g.rt.Get(), nullptr, g.rtv->GetCPUDescriptorHandleForHeapStart());
    return true;
}

// Frame f: `n` objects' blocks written (the first `moving` driving), one draw each with its root-2 block, submitted,
// the layer's end of frame. Returns the CPU time of recording the draws (us).
void (*frameEnd)(Gpu&) = nullptr;    // (the volumes' test: our own list at the frame's end)
bool distinctMeshes = false;         // (each draw its own base vertex: its own mesh)
int passDraws = 0, bundleDraws = 0;  // (the last draws inside a render pass, the ones before them in a bundle)

// The volumes' scenes: the camera's z a frame (it drives forward 0.5 a frame), our own car's part (a draw that
// moves with the camera, 0.5 m ahead of it), worlds handed relative to the camera, a list submitted twice.
float camera_z(int f) {
    return 0.5f * static_cast<float>(f);
}
float camZ = 0;
int ownSlot = -1;
// The real apply()'s scene: two cars right ahead (draws 0 and 1): one at our speed 8 m ahead, one 3 m to the right
// gaining `gain` a frame on it; their rear faces fill the depth.
bool realScene = false;
float gain = 0.5f;
int realFrom = 0;
float car_z(int i, int f) {  // (its centre)
    return camera_z(f) + 10.3f + (i == 1 ? gain * static_cast<float>(f - realFrom) : 0.0f);
}
bool relativeWorlds = false, submitTwice = false;

double frame(Gpu& g, int f, int n, int moving, int lateBy = 1) {
    const size_t base = static_cast<size_t>(f % 2) * 2048 * 256;
    camZ = camera_z(f);
    for (int i = 0; i < n; ++i) {
        Obj now = scene_obj(i, f, moving, 1.5f), before = scene_obj(i, f - lateBy, moving, 1.5f);
        if (i == ownSlot) now.x = before.x = 0, now.z = camera_z(f) + 0.5f, before.z = camera_z(f - lateBy) + 0.5f;
        if (realScene && i < 2)
            now.x = before.x = i == 0 ? 0.0f : 3.0f, now.yaw = before.yaw = 0, now.z = car_z(i, f),
            before.z = car_z(i, f - lateBy);
        if (relativeWorlds)  // (each frame's world about its own camera: prevWorld the frame before's as it was)
            now.z -= camZ, before.z -= camera_z(f - lateBy);
        const mv::ObjDraw d = draw_of(now, before);
        std::memcpy(g.mapped + base + static_cast<size_t>(i) * 256, d.f, sizeof(d.f));
    }
    g.al->Reset();
    g.l->Reset(g.al.Get(), nullptr);
    g.l->SetGraphicsRootSignature(g.root.Get());
    g.l->SetPipelineState(g.pso.Get());
    g.l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_INDEX_BUFFER_VIEW iv{g.ib->GetGPUVirtualAddress(), 6, DXGI_FORMAT_R16_UINT};
    g.l->IASetIndexBuffer(&iv);
    const D3D12_GPU_VIRTUAL_ADDRESS va = g.up->GetGPUVirtualAddress();
    g.l->SetGraphicsRootConstantBufferView(0, va + (3ull << 20));
    g.l->SetGraphicsRootConstantBufferView(1, va + (3ull << 20) + 256);
    const auto t0 = std::chrono::steady_clock::now();
    int i = 0;
    for (; i < n - passDraws - bundleDraws; ++i) {
        g.l->SetGraphicsRootConstantBufferView(2, va + base + static_cast<UINT64>(i) * 256);
        g.l->DrawIndexedInstanced(3, i == 0 ? 1 : 2, 0, distinctMeshes ? i : 0, 0);  // (draw 0 tyre-like)
    }
    if (bundleDraws) {  // (draws in a bundle: a replay would write later)
        g.bundleAl->Reset();
        g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, g.bundleAl.Get(), g.pso.Get(),
                                 IID_PPV_ARGS(g.bundle.ReleaseAndGetAddressOf()));
        g.bundle->SetGraphicsRootSignature(g.root.Get());
        g.bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.bundle->IASetIndexBuffer(&iv);
        g.bundle->SetGraphicsRootConstantBufferView(0, va + (3ull << 20));
        g.bundle->SetGraphicsRootConstantBufferView(1, va + (3ull << 20) + 256);
        const int end = std::min(n, i + bundleDraws);
        for (int k = i; k < end; ++k) {
            g.bundle->SetGraphicsRootConstantBufferView(2, va + base + static_cast<UINT64>(k) * 256);
            g.bundle->DrawIndexedInstanced(3, 2, 0, distinctMeshes ? k : 0, 0);
        }
        g.bundle->Close();
        g.l->ExecuteBundle(g.bundle.Get());
        i = end;
    }
    if (passDraws) {  // (draws inside a render pass, last in the list: never a copy of ours there; the service takes a pass
                      // as running to its list's end where EndRenderPass isn't followed)
        ComPtr<ID3D12GraphicsCommandList4> l4;
        g.l.As(&l4);
        D3D12_RENDER_PASS_RENDER_TARGET_DESC rt{};
        rt.cpuDescriptor = g.rtv->GetCPUDescriptorHandleForHeapStart();
        rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
        rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        l4->BeginRenderPass(1, &rt, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
        for (; i < n; ++i) {
            g.l->SetGraphicsRootConstantBufferView(2, va + base + static_cast<UINT64>(i) * 256);
            g.l->DrawIndexedInstanced(3, 2, 0, distinctMeshes ? i : 0, 0);
        }
        l4->EndRenderPass();
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    g.l->Close();
    ID3D12CommandList* lists[] = {g.l.Get()};
    g.q->ExecuteCommandLists(1, lists);
    if (submitTwice) g.q->ExecuteCommandLists(1, lists);  // (its copies run twice: not this frame's proof)
    mv::object_motion_frame();
    if (frameEnd) frameEnd(g);
    g.wait();
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
    return us;
}

void volumes(Gpu& g, int& f);

void recorder() {
    mv::Options o;
    o.eyeW = o.eyeH = 64;
    o.stages = mv::kStagePost;
    o.liveEyes = true;  // (the game's buffers followed: the recorder finds the blocks' upload buffer)
    if (!mv::early(o)) return check(false, "object motion: the service's hooks on");
    Gpu g;
    if (!make(g)) return check(false, "object motion: WARP, the session, the pipeline, the buffers");
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
    constexpr int kN = 1000, kMoving = 30;
    // The per-draw CPU time: the key off, then on between pairs (one load), then on a sampled frame.
    double off = 0, on = 0, armed = 0;
    for (int f = 1; f <= 4; ++f) off += frame(g, f, kN, kMoving);
    mv::set_object_motion_log(true);
    int f = 5;
    mv::ObjectMotionTestResult r{};
    int armedFrames = 0, plainFrames = 0;
    for (; f < 40 && r.pairs < 1; ++f) {
        const bool sampled = mv::object_motion_armed_for_tests();
        const double us = frame(g, f, kN, kMoving);
        r = mv::object_motion_last_for_tests();
        if (sampled) {
            armed += us, ++armedFrames;
        } else if (plainFrames < 4) {
            on += us, ++plainFrames;
        }
    }
    const bool layout = r.pairs == 1 && !r.layoutWhy && r.landed[0] == kN && r.landed[1] == kN;
    gate("recorder_layout", layout,
         "pair read back: slots " + std::to_string(r.slots[0]) + "/" + std::to_string(r.slots[1]) + ", landed " +
             std::to_string(r.landed[0]) + "/" + std::to_string(r.landed[1]) + ", not seen made " +
             std::to_string(r.unseen) + ", layout " + (r.layoutWhy ? r.layoutWhy : "recognised"));
    gate("recorder_objects", r.cars == kMoving && !r.cameraKnown,
         "moving objects " + std::to_string(r.cars) + " of " + std::to_string(kMoving) +
             " (each 10 m apart), distance " + (r.cameraKnown ? "known" : "not known (no MSAA route here: said)"));
    gate("recorder_prev_world", layout && r.movingMatched == kMoving && r.movingPrevIsBefore == kMoving,
         "moving matched " + std::to_string(r.movingMatched) + ", prevWorld the frame before's " +
             std::to_string(r.movingPrevIsBefore) + ", static " + std::to_string(r.statics) + " (shifted " +
             std::to_string(r.staticsShifted) + "), moving groups " + std::to_string(r.groups));
    // Control: blocks whose prevWorld is a frame late: the next pair must say it isn't the frame before's.
    mv::object_motion_every_for_tests(true);
    mv::ObjectMotionTestResult late{};
    for (int k = 0; k < 30 && late.pairs < 2; ++k, ++f) {
        frame(g, f, kN, kMoving, 2);
        late = mv::object_motion_last_for_tests();
    }
    control("recorder_prev_world", late.pairs == 2 && late.movingMatched == kMoving && late.movingPrevIsBefore == 0,
            "prevWorld a frame late: of " + std::to_string(late.movingMatched) +
                " moving, taken as the frame "
                "before's " +
                std::to_string(late.movingPrevIsBefore));
    // Draws in a render pass and a bundle: none copied, each counted; control: the direct draws beside them copied.
    passDraws = 100, bundleDraws = 100;
    mv::object_motion_every_for_tests(true);
    mv::ObjectMotionTestResult in{};
    for (int k = 0; k < 30 && in.pairs < 3; ++k, ++f) {
        frame(g, f, kN, kMoving);
        in = mv::object_motion_last_for_tests();
    }
    passDraws = bundleDraws = 0;
    gate("recorder_refused", in.pairs == 3 && in.slots[1] == kN - 200 && in.landed[1] == kN - 200,
         "a bundle's 100 draws and a render pass's 100: copied " + std::to_string(in.slots[1] - (kN - 200)) +
             " (the direct draws " + std::to_string(kN - 200) + " copied, " + std::to_string(in.landed[1]) +
             " landed); refused as seen by the hook: render pass " + std::to_string(in.inPass) + ", bundle " +
             std::to_string(in.inBundle));
    // Control: the same 200 draws recorded directly are copied (the count above would see them).
    mv::object_motion_every_for_tests(true);
    mv::ObjectMotionTestResult direct{};
    for (int k = 0; k < 30 && direct.pairs < 4; ++k, ++f) {
        frame(g, f, kN, kMoving);
        direct = mv::object_motion_last_for_tests();
    }
    control(
        "recorder_refused", direct.pairs == 4 && direct.slots[1] != kN - 200,
        "the same draws recorded directly: copied " + std::to_string(direct.slots[1]) + " of " + std::to_string(kN));
    // The key off and on inside a pair: the read-backs lists may still write are retired, not reused.
    mv::object_motion_every_for_tests(true);
    for (int k = 0; k < 6 && !mv::object_motion_armed_for_tests(); ++k, ++f) frame(g, f, kN, kMoving);
    const uint32_t retiredBefore = mv::object_motion_last_for_tests().retired;
    frame(g, f++, kN, kMoving);  // (the pair's first frame recorded, its read-back armed)
    mv::set_object_motion_log(false);
    mv::set_object_motion_log(true);  // (a fresh budget: the next pair analysed is its first)
    mv::ObjectMotionTestResult again{};
    for (int k = 0; k < 30 && again.pairs != 1; ++k, ++f) {
        frame(g, f, kN, kMoving);
        again = mv::object_motion_last_for_tests();
    }
    gate("recorder_rearm",
         again.pairs == 1 && again.retired > retiredBefore && !again.layoutWhy && again.movingPrevIsBefore == kMoving,
         "switched off and on inside a pair: read-backs retired " + std::to_string(again.retired - retiredBefore) +
             ", the next pair " + (again.layoutWhy ? again.layoutWhy : "recognised") + ", prevWorld right " +
             std::to_string(again.movingPrevIsBefore) + " of " + std::to_string(kMoving));
    // A read-back of ours that can't be made at a re-arm: that pair isn't armed (said), nothing mapped; control: the
    // next pair, the read-back made, is armed and read.
    mv::object_motion_every_for_tests(true);
    for (int k = 0; k < 6 && !mv::object_motion_armed_for_tests(); ++k, ++f) frame(g, f, kN, kMoving);
    frame(g, f++, kN, kMoving);  // (the pair's first frame recorded: its read-backs retired at the next arming)
    mv::set_object_motion_log(false);
    mv::set_object_motion_log(true);
    mv::object_motion_make_fails_for_tests(1);
    frame(g, f++, kN, kMoving);  // (the arming: one read-back not made)
    const mv::ObjectMotionTestResult failed = mv::object_motion_last_for_tests();
    const bool armedAfterFail = mv::object_motion_armed_for_tests();
    mv::object_motion_make_fails_for_tests(0);
    mv::object_motion_every_for_tests(true);
    mv::ObjectMotionTestResult after{};
    for (int k = 0; k < 30 && after.pairs != 1; ++k, ++f) {
        frame(g, f, kN, kMoving);
        after = mv::object_motion_last_for_tests();
    }
    const bool notArmed = after.notArmed >= 1 && !armedAfterFail;
    gate("recorder_no_readback", notArmed,
         "a read-back not made at a re-arm: pairs not armed " + std::to_string(after.notArmed) + ", armed anyway " +
             (armedAfterFail ? "yes" : "no") + " (last pair before: " + std::to_string(failed.pairs) + ")");
    control("recorder_no_readback", after.pairs == 1 && !after.layoutWhy && after.landed[1] == kN,
            "the next pair with its read-backs made: " + std::string(after.layoutWhy ? after.layoutWhy : "recognised") +
                ", landed " + std::to_string(after.landed[1]) + " of " + std::to_string(kN) +
                " (a pair that is read: not the refused one)");
    mv::set_object_motion_log(false);
    volumes(g, f);
    const double perOff = off / 4 / kN, perArmed = armedFrames ? armed / armedFrames / kN : 0,
                 perOn = plainFrames ? on / plainFrames / kN : 0;
    std::printf(
        "object motion: per draw (this PC, WARP, the service's whole draw hook included): key off %.3f us, on between "
        "pairs %.3f us, on a sampled frame %.3f us (%d frames)\n",
        perOff, perOn, perArmed, armedFrames);
    gate("recorder_cost", perArmed > 0 && perArmed - perOff < 5.0,
         "a sampled frame's extra per draw " + std::to_string(perArmed - perOff) + " us (bounded by 5 us)");
}

// ---- B: the moving draws as volumes (the volumes' entry handed by the test: what it is given is checked)

// A part's world turning by `deg` a frame about its own local axis `axis` (0 x, 1 y, 2 z), at x along the road.
mv::ObjMatrix turned(float deg, int axis, float x) {
    const float r = deg * 0.01745329f, c = std::cos(r), s = std::sin(r);
    mv::ObjMatrix m;
    for (int i = 0; i < 4; ++i) m.m[i][i] = 1;
    const int a = (axis + 1) % 3, bb = (axis + 2) % 3;
    m.m[a][a] = c, m.m[a][bb] = s, m.m[bb][a] = -s, m.m[bb][bb] = c;
    m.m[3][0] = x;
    return m;
}

void spin_and_budget() {
    // A wheel (its narrow axis x) spinning 10 degrees a frame about it: spins; control: the same wheel steered 10
    // degrees about its upright axis, and a body turning, don't.
    const float wlo[3] = {-0.15f, -0.33f, -0.33f}, whi[3] = {0.15f, 0.33f, 0.33f};
    const float blo[3] = {-1, 0, -2.3f}, bhi[3] = {1, 1.25f, 2.3f};
    const bool spin = mv::obj_spins(turned(10, 0, 0), turned(0, 0, 0), wlo, whi);
    gate("volume_spin", spin,
         std::string("a wheel turning 10 deg a frame about its axle: spinning ") + (spin ? "yes" : "no"));
    const bool steer = mv::obj_spins(turned(10, 1, 0), turned(0, 1, 0), wlo, whi);
    const bool body = mv::obj_spins(turned(10, 1, 0), turned(0, 1, 0), blo, bhi);
    control("volume_spin", !steer && !body,
            std::string("steered 10 deg (upright axis): ") + (steer ? "spinning" : "not") +
                "; a body turning: " + (body ? "spinning" : "not"));
    // Shapes: a spinning wheel a cylinder whose radius holds its round outline; anything not seen spinning a box that
    // holds its corners. Control: a disc-like plate (not spinning) taken as a cylinder would lose its corners.
    const mv::ObjVolumeShape cyl = mv::obj_volume_shape(wlo, whi, true), plate = mv::obj_volume_shape(wlo, whi, false);
    gate("volume_shape_spin",
         cyl.shape == SQVFR_VOLUME_CYLINDER && cyl.extents[0] >= 0.33f && cyl.axis[0] == 1 &&
             plate.shape == SQVFR_VOLUME_BOX && plate.extents[1] >= 0.33f && plate.extents[2] >= 0.33f,
         "spinning: cylinder radius " + std::to_string(cyl.extents[0]) + "; not spinning: box " +
             std::to_string(plate.extents[1]) + " x " + std::to_string(plate.extents[2]));
    const float corner = std::sqrt(0.33f * 0.33f * 2);
    control("volume_shape_spin", cyl.extents[0] < corner,
            "a square plate's corner at " + std::to_string(corner) + " m lies outside a cylinder of radius " +
                std::to_string(cyl.extents[0]) + " (so a plate not seen spinning keeps its box)");
    // The budget: 30 cars of 30 parts (3 matrix groups each: a body, wheels, the rest) spread ahead of and behind us.
    // Every car gets a volume; the nearest on screen part by part; total within 256. A car 60 m ahead before one 20 m
    // behind. Control: part by part only (the old order) leaves cars without any.
    std::unordered_map<uint64_t, mv::ObjMesh> meshes;
    std::vector<uint64_t> slots;
    for (uint32_t car = 0; car < 30; ++car) {
        const float z = car == 0 ? 60.0f : car == 1 ? -20.0f : 8.0f + 6.0f * static_cast<float>(car);
        for (uint32_t part = 0; part < 30; ++part) {
            mv::ObjMesh m;
            m.bounds = true, m.lastMoved = m.lastSeen = 100;
            for (int k = 0; k < 3; ++k) m.lo[k] = -0.3f, m.hi[k] = 0.3f;
            if (part == 0) m.lo[0] = -1, m.hi[0] = 1, m.lo[2] = -2.3f, m.hi[2] = 2.3f;
            m.place[0] = 3.0f * static_cast<float>(car % 3), m.place[2] = z;
            m.world.m[0][0] = m.world.m[1][1] = m.world.m[2][2] = m.world.m[3][3] = 1;
            m.world.m[3][0] = m.place[0], m.world.m[3][2] = z;
            m.group = 1000ull * car + (part == 0 ? 0 : part < 5 ? 1 : 2), m.object = 1 + car;
            const uint64_t key = 100000ull * car + part;
            meshes[key] = m, slots.push_back(key);
        }
    }
    const float cam[3] = {}, fwd[3] = {0, 0, 1};
    const mv::ObjPlan plan = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160);
    size_t at0 = plan.v.size(), at1 = plan.v.size();
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, int>> covered;  // (object -> its groups with a volume)
    for (size_t i = 0; i < plan.v.size(); ++i) {
        const mv::ObjMesh& m = meshes.at(slots[plan.v[i].slot]);
        if (m.object == 1 && at0 == plan.v.size()) at0 = i;
        if (m.object == 2 && at1 == plan.v.size()) at1 = i;
        covered[m.object][m.group] = 1;
    }
    uint32_t whole = 0;  // (cars with every group covered: by its parts, its groups, or one box over all)
    for (auto& c : covered) whole += c.second.size() == 3 || plan.perObject ? 1 : 0;
    const bool aheadFirst = at0 < at1;
    gate("volume_budget",
         plan.v.size() <= 256 && plan.leftOut == 0 && plan.objects == 30 && plan.perPart > 0 && aheadFirst &&
             whole == 30,
         "30 cars x 30 parts: volumes " + std::to_string(plan.v.size()) + ", per part " + std::to_string(plan.perPart) +
             " cars (" + std::to_string(plan.perPartDraws) + " draws), per group " + std::to_string(plan.perGroup) +
             " (" + std::to_string(plan.groups) + "), one box " + std::to_string(plan.perObject) + ", left out " +
             std::to_string(plan.leftOut) + ", cars with every part group covered " + std::to_string(whole) +
             "; the car 60 m ahead before the one 20 m behind " + (aheadFirst ? "yes" : "no"));
    const mv::ObjPlan flat = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 256);
    const std::vector<uint32_t> perDraw = mv::obj_pick(slots, meshes, 101, 60, cam, 256);
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, int>> flatCovered;
    for (uint32_t s : perDraw) flatCovered[meshes.at(slots[s]).object][meshes.at(slots[s]).group] = 1;
    uint32_t flatWhole = 0;
    for (auto& c : flatCovered) flatWhole += c.second.size() == 3 ? 1 : 0;
    control("volume_budget", flatWhole < 30,
            "a volume per draw only, 256 of them: cars with every part group covered " + std::to_string(flatWhole) +
                " of 30 (the plan with no part share left out " + std::to_string(flat.leftOut) + ")");
}

// ---- B: loose boxes. A scene on the CPU: a camera 1.1 m over the road, cars ahead and beside us. Each part's
// surface (boxes, wheels as cylinders, thin wings) against the volumes made from the parts' bounds (boxes; wheels seen
// spinning as cylinders). Each pixel's point (its surface, or the road) goes to the smallest volume holding it, as
// apply() does. Measured: a car's pixels caught by its own volumes, road pixels caught by a car's.
struct Solid {
    int car;        // -1: none
    bool cylinder;  // about x (a wheel)
    float c[3], e[3];
};
// The ray (origin o, direction d) against a solid: the distance to its first hit, or -1.
float hit_solid(const Solid& s, const float (&o)[3], const float (&d)[3]) {
    if (!s.cylinder) {
        float t0 = 0, t1 = 1e30f;
        for (int k = 0; k < 3; ++k) {
            const float lo = s.c[k] - s.e[k], hi = s.c[k] + s.e[k];
            if (std::fabs(d[k]) < 1e-9f) {
                if (o[k] < lo || o[k] > hi) return -1;
                continue;
            }
            float a = (lo - o[k]) / d[k], bb = (hi - o[k]) / d[k];
            if (a > bb) std::swap(a, bb);
            t0 = std::max(t0, a), t1 = std::min(t1, bb);
        }
        return t0 <= t1 && t0 > 0 ? t0 : -1;
    }
    // (a cylinder about x: radius e[1], half width e[0])
    const float oy = o[1] - s.c[1], oz = o[2] - s.c[2];
    const float A = d[1] * d[1] + d[2] * d[2], B = 2 * (oy * d[1] + oz * d[2]), C = oy * oy + oz * oz - s.e[1] * s.e[1];
    float best = -1;
    if (A > 1e-12f) {
        const float disc = B * B - 4 * A * C;
        if (disc >= 0)
            for (float t : {(-B - std::sqrt(disc)) / (2 * A), (-B + std::sqrt(disc)) / (2 * A)})
                if (t > 0 && std::fabs(o[0] + t * d[0] - s.c[0]) <= s.e[0] && (best < 0 || t < best)) best = t;
    }
    for (float sx : {-1.0f, 1.0f})  // (its two faces)
        if (std::fabs(d[0]) > 1e-9f) {
            const float t = (s.c[0] + sx * s.e[0] - o[0]) / d[0];
            const float y = o[1] + t * d[1] - s.c[1], z = o[2] + t * d[2] - s.c[2];
            if (t > 0 && y * y + z * z <= s.e[1] * s.e[1] && (best < 0 || t < best)) best = t;
        }
    return best;
}
struct Scene {
    std::vector<Solid> surfaces;  // what is drawn
    std::vector<Solid> volumes;   // what the route hands (from the parts' bounds)
};
// A part: its surface (`s`) and its bounds box (`b`, a draw's bounds: lo/hi about the same centre system).
void part(Scene& sc, int car, float x, float z, Solid s, const Solid* bounds = nullptr) {
    s.car = car, s.c[0] += x, s.c[2] += z;
    sc.surfaces.push_back(s);
    Solid v = bounds ? *bounds : s;
    v.car = car, v.c[0] += bounds ? x : 0, v.c[2] += bounds ? z : 0;
    if (bounds == nullptr) v.c[0] = s.c[0], v.c[2] = s.c[2];
    for (float& e : v.e) e += mv::kObjVolumeMargin;  // (as obj_volume_shape hands them)
    sc.volumes.push_back(v);
}
void wheels(Scene& sc, int car, float x, float z, float track, float base, float r, float w) {
    for (float sx : {-1.0f, 1.0f})
        for (float sz : {-1.0f, 1.0f}) part(sc, car, x + sx * track, z + sz * base, {0, true, {0, r, 0}, {w, r, r}});
}
// A formula-like car (`joined`: the body drawn as one draw: its bounds the tub, nose and sidepods' union).
void formula(Scene& sc, int car, float x, float z, bool joined) {
    const Solid nose{0, false, {0, 0.25f, 1.6f}, {0.15f, 0.15f, 0.9f}};
    const Solid tub{0, false, {0, 0.4f, 0.0f}, {0.4f, 0.35f, 0.8f}};
    const Solid pods{0, false, {0, 0.3f, -1.4f}, {0.7f, 0.27f, 1.0f}};
    const Solid body{0, false, {0, 0.4f, 0.1f}, {0.7f, 0.37f, 2.4f}};  // (their union's box)
    if (joined) {
        part(sc, car, x, z, nose, &body), sc.volumes.pop_back();
        part(sc, car, x, z, tub, &body), sc.volumes.pop_back();
        part(sc, car, x, z, pods, &body);
    } else {
        part(sc, car, x, z, nose), part(sc, car, x, z, tub), part(sc, car, x, z, pods);
    }
    part(sc, car, x, z, {0, false, {0, 0.1f, 2.6f}, {0.9f, 0.05f, 0.25f}});    // front wing
    part(sc, car, x, z, {0, false, {0, 0.95f, -2.4f}, {0.5f, 0.12f, 0.2f}});   // rear wing
    part(sc, car, x, z, {0, false, {0, 0.85f, 0.25f}, {0.3f, 0.05f, 0.35f}});  // halo
    wheels(sc, car, x, z, 0.8f, 1.6f, 0.33f, 0.15f);
}
void gt(Scene& sc, int car, float x, float z) {
    part(sc, car, x, z, {0, false, {0, 0.65f, 0}, {1.0f, 0.6f, 2.3f}});           // body
    part(sc, car, x, z, {0, false, {0, 1.35f, -2.1f}, {0.9f, 0.05f, 0.2f}});      // big wing
    part(sc, car, x, z, {0, false, {0, 0.06f, 2.3f}, {0.9f, 0.02f, 0.1f}});       // splitter
    part(sc, car, x, z, {0, false, {1.05f, 1.0f, 0.8f}, {0.08f, 0.05f, 0.06f}});  // mirror housings
    part(sc, car, x, z, {0, false, {-1.05f, 1.0f, 0.8f}, {0.08f, 0.05f, 0.06f}});
    wheels(sc, car, x, z, 0.85f, 1.35f, 0.34f, 0.17f);
}
void suv(Scene& sc, int car, float x, float z) {
    part(sc, car, x, z, {0, false, {0, 1.1f, 0}, {1.0f, 0.7f, 2.4f}});  // body (0.4 m clearance)
    wheels(sc, car, x, z, 0.85f, 1.45f, 0.4f, 0.13f);
}
struct Coverage {
    uint32_t carPx = 0, carOwn = 0, carWrong = 0, roadPx = 0, roadCaught = 0;
};
// The camera at (0, 1.1, 0) looking along +z, 90 degrees wide, w x h pixels; road pixels counted only below the
// horizon within `roadFar` metres.
Coverage measure(const Scene& sc, int w, int h, float roadFar = 40) {
    Coverage cv;
    const float o[3] = {0, 1.1f, 0};
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float d[3] = {(x + 0.5f) / w * 2 - 1, (1 - (y + 0.5f) / h * 2) * h / w, 1};
            float best = 1e30f;
            int car = -1;
            for (const Solid& s : sc.surfaces) {
                const float t = hit_solid(s, o, d);
                if (t > 0 && t < best) best = t, car = s.car;
            }
            const bool road = car < 0 && d[1] < 0 && -o[1] / d[1] < roadFar;
            if (road) best = -o[1] / d[1];
            if (car < 0 && !road) continue;
            const float p[3] = {o[0] + best * d[0], o[1] + best * d[1], o[2] + best * d[2]};
            float smallest = 1e30f;
            int got = -1;
            for (const Solid& v : sc.volumes) {
                bool in;
                if (v.cylinder) {
                    const float dy = p[1] - v.c[1], dz = p[2] - v.c[2];
                    in = std::fabs(p[0] - v.c[0]) <= v.e[0] && dy * dy + dz * dz <= v.e[1] * v.e[1];
                } else {
                    in = std::fabs(p[0] - v.c[0]) <= v.e[0] && std::fabs(p[1] - v.c[1]) <= v.e[1] &&
                         std::fabs(p[2] - v.c[2]) <= v.e[2];
                }
                const float size = v.cylinder ? 3.14159f * v.e[1] * v.e[1] * 2 * v.e[0] : 8 * v.e[0] * v.e[1] * v.e[2];
                if (in && size < smallest) smallest = size, got = v.car;
            }
            if (car >= 0) {
                ++cv.carPx;
                cv.carOwn += got == car ? 1 : 0, cv.carWrong += got >= 0 && got != car ? 1 : 0;
            } else {
                ++cv.roadPx;
                cv.roadCaught += got >= 0 ? 1 : 0;
            }
        }
    return cv;
}
std::string pct(uint32_t a, uint32_t b) {
    char t[32];
    std::snprintf(t, sizeof(t), "%.2f%%", b ? 100.0 * a / b : 0.0);
    return t;
}
void loose_boxes() {
    // Cars ahead and beside us: a formula 8 m ahead, a GT with a big wing 2.6 m to the right and 10 m ahead, an SUV to
    // the left at 12 m, overlapping on screen; three more of each far ahead (30-45 m): 12 cars.
    const auto build = [](bool joined) {
        Scene sc;
        formula(sc, 0, 0, 8, joined), gt(sc, 1, 2.6f, 10), suv(sc, 2, -2.7f, 12);
        if (joined)  // (the control: bounds padded below the floor, as a mesh with its suspension at full droop)
            for (Solid& v : sc.volumes)
                if (!v.cylinder) v.e[1] += 0.06f, v.c[1] -= 0.06f;
        for (int k = 0; k < 3; ++k)
            formula(sc, 3 + 3 * k, -3 + 3.0f * k, 30 + 5.0f * k, joined),
                gt(sc, 4 + 3 * k, 3 - 2.5f * k, 33 + 4.0f * k), suv(sc, 5 + 3 * k, -1 + 2.0f * k, 36 + 3.0f * k);
        return sc;
    };
    const Coverage parts = measure(build(false), 320, 180), joined = measure(build(true), 320, 180);
    gate("loose_boxes", parts.carOwn * 1000 >= parts.carPx * 995 && parts.roadCaught * 1000 <= parts.roadPx * 5,
         "12 cars (formula, GT, SUV), each draw's bounds: car pixels " + std::to_string(parts.carPx) +
             " caught by their own car " + pct(parts.carOwn, parts.carPx) + ", by another " +
             pct(parts.carWrong, parts.carPx) + "; road pixels " + std::to_string(parts.roadPx) + " caught by a car " +
             pct(parts.roadCaught, parts.roadPx));
    control("loose_boxes", joined.roadCaught > parts.roadCaught,
            "bounds reaching under the road (the bodies as one draw, padded down 12 cm): road caught " +
                pct(joined.roadCaught, joined.roadPx) + " (" + std::to_string(joined.roadCaught) + " px against " +
                std::to_string(parts.roadCaught) + ")");
}

// ---- B review: the read-back's analysis, cars of one model, levels held, other passes, the cockpit rule

// A read-back of `cars` cars of `parts` parts (each part its own matrix, the first the body), plus `statics`.
void synthetic_readback(int cars, int parts, int statics, int f, bool oneModel, std::vector<mv::ObjDraw>& d,
                        std::vector<uint64_t>& mesh);
// obj_cars as it was before its joins were made cheaper (the reference the same results are checked against).
std::vector<size_t> obj_cars_before(const std::vector<mv::ObjGroup>& g, float grow) {
    struct Car {
        size_t body = 0;
        float inv[3][3] = {}, t[3] = {};
        bool invOk = false;
    };
    std::vector<Car> cars;
    std::vector<size_t> carOf(g.size(), 0);
    for (size_t i = 0; i < g.size(); ++i) {
        const mv::ObjGroup& x = g[i];
        const float p[3] = {x.world.m[3][0], x.world.m[3][1], x.world.m[3][2]};
        Car* in = nullptr;
        float best = 1e30f;
        for (Car& c : cars) {
            const mv::ObjGroup& body = g[c.body];
            if (body.hi[0] < body.lo[0] || !c.invOk) continue;
            float q[3];
            const float d[3] = {p[0] - c.t[0], p[1] - c.t[1], p[2] - c.t[2]};
            for (int j = 0; j < 3; ++j) q[j] = d[0] * c.inv[0][j] + d[1] * c.inv[1][j] + d[2] * c.inv[2][j];
            bool inside = true;
            float depth = 0;
            for (int k = 0; k < 3; ++k) {
                inside = inside && q[k] >= body.lo[k] - grow && q[k] <= body.hi[k] + grow;
                const float half = std::max(0.5f * (body.hi[k] - body.lo[k]), 1e-3f);
                depth = std::max(depth, std::fabs(q[k] - 0.5f * (body.lo[k] + body.hi[k])) / half);
            }
            if (inside && depth < best) best = depth, in = &c;
        }
        if (!in) {
            cars.push_back({});
            in = &cars.back();
            in->body = i;
            float e[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
            mv::ObjMatrix noT = x.world;
            noT.m[3][0] = noT.m[3][1] = noT.m[3][2] = 0;
            in->invOk = true;
            for (int r = 0; r < 3 && in->invOk; ++r) in->invOk = mv::obj_to_local(noT, e[r], in->inv[r]);
            for (int k = 0; k < 3; ++k) in->t[k] = x.world.m[3][k];
        }
        carOf[i] = static_cast<size_t>(in - cars.data());
    }
    return carOf;
}
bool same_meshes(const std::unordered_map<uint64_t, mv::ObjMesh>& a,
                 const std::unordered_map<uint64_t, mv::ObjMesh>& b) {
    if (a.size() != b.size()) return false;
    for (const auto& [k, x] : a) {
        const auto it = b.find(k);
        if (it == b.end()) return false;
        const mv::ObjMesh& y = it->second;
        if (std::memcmp(x.lo, y.lo, sizeof(x.lo)) || std::memcmp(x.hi, y.hi, sizeof(x.hi)) ||
            std::memcmp(x.place, y.place, sizeof(x.place)) || std::memcmp(x.world.m, y.world.m, sizeof(x.world.m)) ||
            x.lastSeen != y.lastSeen || x.lastMoved != y.lastMoved || x.spinSeen != y.spinSeen || x.group != y.group ||
            x.object != y.object || x.occurrences != y.occurrences || x.worlds != y.worlds || x.shared != y.shared ||
            x.bounds != y.bounds)
            return false;
    }
    return true;
}
// obj_learn's cost at one size: the spread of 20 timed runs (best, median, worst) and one more run split by step.
void learn_cost_detail(const char* what, const std::vector<mv::ObjDraw>& d, const std::vector<uint64_t>& mesh,
                       std::vector<double> all) {
    std::sort(all.begin(), all.end());
    std::unordered_map<uint64_t, mv::ObjMesh> meshes;
    mv::obj_learn(d, mesh, 1, meshes);  // (warm, as a session's later read-backs are)
    mv::ObjLearnSteps s;
    mv::obj_learn(d, mesh, 2, meshes, &s);
    std::printf("     learn cost, %s: best %.1f us, median %.1f us, worst %.1f us of 20; one run by step: moving "
                "draws found %.1f, grouped %.1f, groups ordered %.1f, objects joined %.1f, worlds counted %.1f, ids "
                "%.1f, meshes updated %.1f us\n",
                what, all.front(), all[all.size() / 2], all.back(), s.us[0], s.us[1], s.us[2], s.us[3], s.us[4],
                s.us[5], s.us[6]);
    std::fflush(stdout);
}
void synthetic_readback(int cars, int parts, int statics, int f, bool oneModel, std::vector<mv::ObjDraw>& d,
                        std::vector<uint64_t>& mesh) {
    d.clear(), mesh.clear();
    for (int c = 0; c < cars; ++c)
        for (int k = 0; k < parts; ++k) {
            Obj now, before;
            now.x = 4.0f * static_cast<float>(c % 8) + (k ? 0.3f * static_cast<float>(k % 3) : 0);
            now.z = 12.0f * static_cast<float>(c / 8) + 1.0f * f + (k ? 0.2f * static_cast<float>(k % 5) : 0);
            if (k) now.lo[0] = now.lo[1] = now.lo[2] = -0.2f, now.hi[0] = now.hi[1] = now.hi[2] = 0.2f;
            before = now, before.z -= 1.0f;
            now.id = before.id = static_cast<uint32_t>(c * 100 + k);
            d.push_back(draw_of(now, before));
            mesh.push_back(oneModel ? 7000u + k : 10000ull * c + k);
        }
    for (int s = 0; s < statics; ++s) {
        Obj o;
        o.x = 5.0f * s, o.z = -50;
        o.id = 900000u + s;
        d.push_back(draw_of(o, o));
        mesh.push_back(500000ull + s);
    }
}

// obj_prev_verdict and obj_space as they were before their keys were made from the blocks' words and kept sorted
// (the references the same results are checked against), and the moving test before obj_moving_at.
mv::ObjPrevVerdict obj_prev_verdict_before(const std::vector<mv::ObjDraw>& a, const std::vector<mv::ObjDraw>& b,
                                           const float* offset = nullptr) {
    mv::ObjPrevVerdict v;
    std::unordered_map<uint64_t, int> inA, countA, countB;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].landed) {
            const uint64_t k = mv::obj_key(a[i], mv::obj_block(a[i].f));
            inA[k] = static_cast<int>(i), ++countA[k];
        }
    for (const mv::ObjDraw& d : b)
        if (d.landed) ++countB[mv::obj_key(d, mv::obj_block(d.f))];
    for (const mv::ObjDraw& d : b) {
        if (!d.landed) continue;
        const mv::ObjBlock nb = mv::obj_block(d.f);
        const uint64_t k = mv::obj_key(d, nb);
        const auto it = inA.find(k);
        if (it == inA.end()) continue;
        if (countA[k] != 1 || countB[k] != 1) {
            ++v.ambiguous;
            continue;
        }
        ++v.matched;
        const mv::ObjBlock ab = mv::obj_block(a[it->second].f);
        bool allZero = true;
        for (int i = 16; i < 32; ++i) allZero = allZero && d.f[i] == 0;
        mv::ObjMatrix prev = nb.prev;
        if (offset)
            for (int c = 0; c < 3; ++c) prev.m[3][c] += offset[c];
        const bool before = mv::obj_matrix_close(prev, ab.world, 1e-4f, offset ? 0.01f : 1e-4f);
        const bool own = mv::obj_matrix_diff(nb.prev, nb.world) < 1e-6f;
        const bool moved = mv::obj_matrix_diff(nb.world, ab.world) > 1e-5f;
        if (allZero) ++v.zero;
        if (before) ++v.prevIsBefore;
        if (own && moved) ++v.prevIsOwn;
        if (!before && !(own && !moved) && !allZero) ++v.neither;
        if (moved) ++v.movingMatched, v.movingPrevIsBefore += before ? 1 : 0;
    }
    return v;
}
mv::ObjSpace obj_space_before(const std::vector<mv::ObjDraw>& a, const std::vector<mv::ObjDraw>& b) {
    mv::ObjSpace s;
    std::unordered_map<uint64_t, int> inA, countA;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].landed) {
            const uint64_t k = mv::obj_key(a[i], mv::obj_block(a[i].f));
            inA[k] = static_cast<int>(i), ++countA[k];
        }
    std::vector<float> lengths, dx, dy, dz;
    for (const mv::ObjDraw& d : b) {
        if (!d.landed) continue;
        const mv::ObjBlock nb = mv::obj_block(d.f);
        const auto it = inA.find(mv::obj_key(d, nb));
        if (it == inA.end() || countA[it->first] != 1 || mv::obj_moving(nb)) continue;
        const mv::ObjBlock ab = mv::obj_block(a[it->second].f);
        if (mv::obj_moving(ab)) continue;
        ++s.statics;
        lengths.push_back(std::sqrt(nb.world.m[3][0] * nb.world.m[3][0] + nb.world.m[3][1] * nb.world.m[3][1] +
                                    nb.world.m[3][2] * nb.world.m[3][2]));
        if (mv::obj_matrix_diff(nb.world, ab.world) < 1e-6f) {
            ++s.same;
        } else {
            ++s.shifted;
            dx.push_back(nb.world.m[3][0] - ab.world.m[3][0]), dy.push_back(nb.world.m[3][1] - ab.world.m[3][1]);
            dz.push_back(nb.world.m[3][2] - ab.world.m[3][2]);
        }
    }
    const auto median = [](std::vector<float>& v) {
        if (v.empty()) return 0.0f;
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    s.medianTranslation = median(lengths);
    s.shift[0] = median(dx), s.shift[1] = median(dy), s.shift[2] = median(dz);
    return s;
}
bool same_space(const mv::ObjSpace& a, const mv::ObjSpace& b) {
    return a.statics == b.statics && a.same == b.same && a.shifted == b.shifted &&
           std::memcmp(a.shift, b.shift, sizeof(a.shift)) == 0 &&
           std::memcmp(&a.medianTranslation, &b.medianTranslation, sizeof(float)) == 0;
}
bool same_verdict(const mv::ObjPrevVerdict& a, const mv::ObjPrevVerdict& b) {
    return a.matched == b.matched && a.ambiguous == b.ambiguous && a.prevIsBefore == b.prevIsBefore &&
           a.prevIsOwn == b.prevIsOwn && a.movingMatched == b.movingMatched &&
           a.movingPrevIsBefore == b.movingPrevIsBefore && a.neither == b.neither && a.zero == b.zero;
}

// The read-back's checks made cheaper (obj_key_of, obj_moving_at, obj_space and obj_prev_verdict by sorted keys) give
// what they gave before on a race's read-backs: 40 cars of 12 parts and 1500 static draws, some repeated (keys seen
// twice), some not landed, some stored as columns, a NaN and -0 among the words, worlds about the camera; with offline
// timings (a read-back's moving filter, space and prevWorld checks, before and now).
void same_results() {
    std::vector<std::pair<std::vector<mv::ObjDraw>, std::vector<mv::ObjDraw>>> pairs;
    for (int f = 3; f < 7; ++f) {
        std::vector<mv::ObjDraw> a, b;
        std::vector<uint64_t> ma, mb;
        synthetic_readback(40, 12, 1500, f, f % 2 == 0, a, ma);
        synthetic_readback(40, 12, 1500, f + 1, f % 2 == 0, b, mb);
        for (size_t i = 0; i < b.size(); i += 97) b.push_back(b[i]);  // (repeats: ambiguous keys)
        for (size_t i = 5; i < a.size(); i += 131) a.push_back(a[i]);
        for (size_t i = 3; i < b.size(); i += 61) b[i].landed = false;
        for (size_t i = 7; i < b.size(); i += 89)  // (stored as columns: the world and prevWorld transposed)
            for (int m = 0; m < 2; ++m)
                for (int r = 0; r < 4; ++r)
                    for (int c = r + 1; c < 4; ++c) std::swap(b[i].f[m * 16 + r * 4 + c], b[i].f[m * 16 + c * 4 + r]);
        // (static draws, past the cars' 480: a NaN in world and prevWorld alike, -0 against 0, a NaN in the bounds)
        b[487].f[5] = std::nanf(""), b[487].f[21] = b[487].f[5];
        b[489].f[1] = -0.0f, b[489].f[17] = 0.0f;
        b[491].f[40] = std::nanf(""), b[17].f[41] = std::nanf("");
        if (f == 5)  // (worlds about the camera: every static draw shifted by the camera's step)
            for (mv::ObjDraw& d : b) d.f[12] -= 0.7f, d.f[16 + 12] -= 0.7f, d.f[14] += 0.2f, d.f[16 + 14] += 0.2f;
        pairs.push_back({a, b});
    }
    int keys = 0, keysWrong = 0, movingWrong = 0, spaceWrong = 0, verdictWrong = 0;
    for (const auto& [a, b] : pairs) {
        for (const mv::ObjDraw& d : b) {
            ++keys;
            keysWrong += mv::obj_key_of(d) != mv::obj_key(d, mv::obj_block(d.f)) ? 1 : 0;
            movingWrong += mv::obj_moving_at(d.f) != mv::obj_moving(mv::obj_block(d.f)) ? 1 : 0;
        }
        spaceWrong += same_space(mv::obj_space(a, b), obj_space_before(a, b)) ? 0 : 1;
        const float step[3] = {-0.7f, 0, 0.2f};
        verdictWrong += same_verdict(mv::obj_prev_verdict(a, b), obj_prev_verdict_before(a, b)) ? 0 : 1;
        verdictWrong += same_verdict(mv::obj_prev_verdict(a, b, step), obj_prev_verdict_before(a, b, step)) ? 0 : 1;
    }
    const mv::ObjSpace s0 = mv::obj_space(pairs[0].first, pairs[0].second);
    const mv::ObjPrevVerdict v0 = mv::obj_prev_verdict(pairs[0].first, pairs[0].second);
    const bool ok = keysWrong == 0 && movingWrong == 0 && spaceWrong == 0 && verdictWrong == 0 && s0.statics > 1000 &&
                    v0.ambiguous > 0 && v0.movingMatched > 100;
    gate("same_results", ok,
         std::to_string(keys) + " draws: keys wrong " + std::to_string(keysWrong) + ", moving wrong " +
             std::to_string(movingWrong) + "; " + std::to_string(pairs.size()) + " read-back pairs: space wrong " +
             std::to_string(spaceWrong) + ", prevWorld verdicts wrong " + std::to_string(verdictWrong) + " (statics " +
             std::to_string(s0.statics) + ", ambiguous " + std::to_string(v0.ambiguous) + ", moving matched " +
             std::to_string(v0.movingMatched) + ")");
    // Control: one static draw moved in the later read-back is seen by both ways alike (the comparison isn't blind).
    std::vector<mv::ObjDraw> moved = pairs[0].second;
    for (mv::ObjDraw& d : moved)
        if (d.landed && !mv::obj_moving_at(d.f)) {
            d.f[12] += 3.0f, d.f[16 + 12] += 3.0f;
            break;
        }
    control("same_results",
            !same_space(mv::obj_space(pairs[0].first, moved), obj_space_before(pairs[0].first, pairs[0].second)) &&
                same_space(mv::obj_space(pairs[0].first, moved), obj_space_before(pairs[0].first, moved)),
            "one static draw moved 3 m: the space differs from the unmoved one's, and matches the reference's");
    // (offline timing, the medians of 15 runs)
    const auto median_us = [](auto&& fn) {
        std::vector<double> t;
        for (int r = 0; r < 15; ++r) {
            const auto t0 = std::chrono::steady_clock::now();
            fn();
            t.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        }
        std::sort(t.begin(), t.end());
        return t[t.size() / 2];
    };
    const auto& [a, b] = pairs[0];
    volatile uint32_t sink = 0;
    const double filterBefore = median_us([&] {
        for (const mv::ObjDraw& d : b) sink = sink + (d.landed && mv::obj_moving(mv::obj_block(d.f)) ? 1u : 0u);
    });
    const double filterNow = median_us([&] {
        for (const mv::ObjDraw& d : b) sink = sink + (d.landed && mv::obj_moving_at(d.f) ? 1u : 0u);
    });
    const double spaceBefore = median_us([&] { sink = sink + obj_space_before(a, b).statics; });
    const double spaceNow = median_us([&] { sink = sink + mv::obj_space(a, b).statics; });
    std::vector<mv::ObjDraw> ma, mb;
    for (const mv::ObjDraw& d : a)
        if (d.landed && mv::obj_moving_at(d.f)) ma.push_back(d);
    for (const mv::ObjDraw& d : b)
        if (d.landed && mv::obj_moving_at(d.f)) mb.push_back(d);
    const double prevBefore = median_us([&] { sink = sink + obj_prev_verdict_before(ma, mb).matched; });
    const double prevNow = median_us([&] { sink = sink + mv::obj_prev_verdict(ma, mb).matched; });
    std::printf(
        "     read-back checks offline timing (%zu draws, %zu moving): moving filter %.0f us before, %.0f us now; "
        "space %.0f us before, %.0f us now; prevWorld %.0f us before, %.0f us now\n",
        b.size(), mb.size(), filterBefore, filterNow, spaceBefore, spaceNow, prevBefore, prevNow);
    std::fflush(stdout);
}

void review_rules() {
    // 1. A read-back of 1000 draws (40 cars of 12 matrix groups: 480; 520 static): the groups by their world's bits,
    // each draw's group kept. Measured on this PC; control: today's way (obj_groups, each draw against every group
    // again, obj_cars).
    {
        std::vector<mv::ObjDraw> d;
        std::vector<uint64_t> mesh;
        synthetic_readback(40, 12, 520, 50, false, d, mesh);
        std::unordered_map<uint64_t, mv::ObjMesh> meshes;
        mv::ObjLearnt learnt;
        double us = 1e9;  // (the best of 20: other builds share this PC)
        std::vector<double> all;
        for (int r = 0; r < 20; ++r) {
            const auto t0 = std::chrono::steady_clock::now();
            learnt = mv::obj_learn(d, mesh, 100 + r, meshes);
            all.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
            us = std::min(us, all.back());
        }
        learn_cost_detail("1000 draws, 480 moving groups", d, mesh, all);
        {  // The same results: the joins against obj_cars as it was, and the scratch kept between read-backs
           // leaving nothing behind (A, then a different B, then A again with a new map: A's meshes the same).
            size_t groupsChecked = 0, differ = 0;
            for (const auto& [cars, parts, statics, one] :
                 {std::tuple<int, int, int, bool>{40, 12, 520, false}, {20, 3, 30, true}, {5, 3, 85, false},
                  {30, 30, 100, false}}) {
                std::vector<mv::ObjDraw> dd;
                std::vector<uint64_t> mm;
                synthetic_readback(cars, parts, statics, 50, one, dd, mm);
                const std::vector<mv::ObjGroup> g = mv::obj_groups(dd);
                std::vector<size_t> now;
                mv::obj_cars(g, 0.3f, &now);
                differ += now != obj_cars_before(g, 0.3f) ? 1 : 0, groupsChecked += g.size();
            }
            std::vector<mv::ObjDraw> db;
            std::vector<uint64_t> mb;
            synthetic_readback(20, 3, 30, 50, true, db, mb);
            std::unordered_map<uint64_t, mv::ObjMesh> first, other, again;
            const mv::ObjLearnt l1 = mv::obj_learn(d, mesh, 7, first);
            mv::obj_learn(db, mb, 8, other);
            const mv::ObjLearnt l3 = mv::obj_learn(d, mesh, 7, again);
            const bool same = same_meshes(first, again) && l1.groups == l3.groups && l1.objects == l3.objects &&
                              l1.shared == l3.shared;
            gate("learn_same", differ == 0 && same && groupsChecked > 0,
                 "objects joined as before in " + std::to_string(4 - differ) + " of 4 read-backs (" +
                     std::to_string(groupsChecked) + " groups); a read-back learnt again after another: the same " +
                     std::to_string(first.size()) + " meshes " + (same ? "yes" : "NO"));
            std::unordered_map<uint64_t, mv::ObjMesh> later;  // (control: the same read-back a frame later differs)
            mv::obj_learn(d, mesh, 9, later);
            control("learn_same", !same_meshes(first, later),
                    "the comparison on the same draws learnt at another frame stamp: the same " +
                        std::string(same_meshes(first, later) ? "yes" : "no"));
        }
        {  // (ACE's real size: about 100 draws, 15 moving groups)
            std::vector<mv::ObjDraw> d2;
            std::vector<uint64_t> mesh2;
            synthetic_readback(5, 3, 85, 50, false, d2, mesh2);
            std::unordered_map<uint64_t, mv::ObjMesh> m2;
            std::vector<double> all2;
            for (int r = 0; r < 20; ++r) {
                const auto t0 = std::chrono::steady_clock::now();
                mv::obj_learn(d2, mesh2, 100 + r, m2);
                all2.push_back(
                    std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
            }
            learn_cost_detail("ACE's size, 100 draws, 15 moving groups", d2, mesh2, all2);
        }
        size_t found = 0;
        double usOld = 1e9;
        for (int r = 0; r < 20; ++r) {
            const auto t1 = std::chrono::steady_clock::now();
            const std::vector<mv::ObjGroup> g = mv::obj_groups(d);
            std::vector<size_t> carOf;
            mv::obj_cars(g, 0.3f, &carOf);
            for (const mv::ObjDraw& x : d) {
                const mv::ObjBlock k = mv::obj_block(x.f);
                for (size_t i = 0; i < g.size(); ++i)
                    if (mv::obj_matrix_diff(g[i].world, k.world) < 1e-6f) {
                        found += i;
                        break;
                    }
            }
            usOld = std::min(usOld,
                             std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t1).count());
        }
        gate("volume_learn_cost", learnt.groups == 480 && us < 300,
             "1000 draws, 480 moving groups: groups " + std::to_string(learnt.groups) + ", objects " +
                 std::to_string(learnt.objects) + ", " + std::to_string(us) + " us a read-back (bound 300 us)");
        control("volume_learn_cost", usOld > us,
                "today's way: " + std::to_string(usOld) + " us a read-back (" + std::to_string(found % 2) + ")");
    }
    // 2. Twenty cars of one model (each part's mesh shared by all twenty, each car its own matrices): every car's
    // parts handed with their own draws. Control: the mesh's one object (today's) collapses them.
    {
        std::vector<mv::ObjDraw> d;
        std::vector<uint64_t> mesh;
        synthetic_readback(20, 3, 30, 50, true, d, mesh);
        std::unordered_map<uint64_t, mv::ObjMesh> meshes;
        mv::obj_learn(d, mesh, 100, meshes);
        std::vector<uint64_t> slots(mesh.begin(), mesh.begin() + 60);
        const float cam[3] = {0, 0, 0}, fwd[3] = {0, 0, 1};
        const mv::ObjPlan plan = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160);
        gate("volume_one_model", plan.v.size() == 60 && meshes[7000].shared,
             "20 cars of one model, 3 parts each: volumes " + std::to_string(plan.v.size()) +
                 " of 60, the body's mesh " +
                 (meshes[7000].shared ? "shared (" + std::to_string(meshes[7000].worlds) + " worlds)" : "not shared"));
        for (auto& m : meshes) m.second.shared = false, m.second.worlds = 0, m.second.object = 7000;  // (today's)
        const mv::ObjPlan old = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160);
        control("volume_one_model", old.objects < 20,
                "one object for the mesh (today's): objects " + std::to_string(old.objects) + " of 20");
    }
    // 3. Levels held: 30 cars whose order wanders frame to frame around the part share's cut; level changes over 100
    // frames. Control: without the memory.
    {
        std::unordered_map<uint64_t, mv::ObjMesh> meshes;
        std::vector<uint64_t> slots;
        for (uint32_t car = 0; car < 30; ++car)
            for (uint32_t part = 0; part < 30; ++part) {
                mv::ObjMesh m;
                m.bounds = true, m.lastMoved = m.lastSeen = 100;
                for (int k = 0; k < 3; ++k) m.lo[k] = -0.3f - 0.001f * part, m.hi[k] = 0.3f;  // (each part its box)
                if (part == 0) m.lo[0] = -1, m.hi[0] = 1, m.lo[2] = -2.3f, m.hi[2] = 2.3f;
                m.group = 1000ull * car + (part == 0 ? 0 : part < 5 ? 1 : 2), m.object = 1 + car, m.worlds = 1;
                meshes[100000ull * car + part] = m, slots.push_back(100000ull * car + part);
            }
        const float cam[3] = {}, fwd[3] = {0, 0, 1};
        std::unordered_map<uint64_t, mv::ObjLevelMemo> memo;
        uint32_t changes = 0, changesOld = 0, seed = 12345;
        std::unordered_map<uint64_t, int> lastLevelOld;
        for (uint32_t frame = 0; frame < 100; ++frame) {
            for (uint32_t car = 0; car < 30; ++car) {  // (10-40 m, wandering +-0.6 m a frame)
                seed = seed * 1664525u + 1013904223u;
                const float z = 10.0f + static_cast<float>(car) + 0.6f * ((seed >> 8 & 1023) / 511.5f - 1.0f);
                for (uint32_t part = 0; part < 30; ++part) {
                    meshes[100000ull * car + part].place[2] = z;
                    meshes[100000ull * car + part].lastMoved = 101 + frame;
                }
            }
            changes += mv::obj_plan(slots, meshes, 101 + frame, 60, cam, fwd, 256, 160, 0, &memo).levelChanges;
            std::unordered_map<uint64_t, mv::ObjLevelMemo> none;
            mv::obj_plan(slots, meshes, 101 + frame, 60, cam, fwd, 256, 160, 0, &none);
            for (auto& x : none) {
                const auto w = lastLevelOld.find(x.first);
                if (w != lastLevelOld.end() && w->second != x.second.level) ++changesOld;
                lastLevelOld[x.first] = x.second.level;
            }
        }
        gate("volume_levels_held", changes <= 30,
             "30 cars over 100 frames, their order wandering: level changes " + std::to_string(changes) +
                 " (held 15 frames)");
        control("volume_levels_held", changesOld > changes,
                "without the memory: level changes " + std::to_string(changesOld));
    }
    // Another pass drawing a part again (its world and bounds the same): counted once. Control: two worlds, both.
    {
        std::vector<mv::ObjDraw> d;
        std::vector<uint64_t> mesh;
        synthetic_readback(1, 1, 10, 50, false, d, mesh);
        d.push_back(d[0]), mesh.push_back(mesh[0]);
        std::unordered_map<uint64_t, mv::ObjMesh> meshes;
        mv::obj_learn(d, mesh, 100, meshes);
        const std::vector<uint64_t> slots = {mesh[0], mesh[0]};
        const float cam[3] = {0, 0, 0}, fwd[3] = {0, 0, 1};
        const mv::ObjPlan plan = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160);
        gate("volume_repeats", plan.v.size() == 1 && plan.repeats == 1,
             "a part drawn twice with one world: volumes " + std::to_string(plan.v.size()) + ", repeats left out " +
                 std::to_string(plan.repeats));
        meshes[mesh[0]].worlds = 2, meshes[mesh[0]].shared = true;
        const mv::ObjPlan two = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160);
        control("volume_repeats", two.v.size() != 1,
                "the same mesh with two worlds: volumes " + std::to_string(two.v.size()));
    }
    // The cockpit rule (ace_object_motion_own=0): parts nearer than the cockpit distance get no volume. Control: own=1.
    {
        std::unordered_map<uint64_t, mv::ObjMesh> meshes;
        mv::ObjMesh dash;
        dash.bounds = true, dash.lastMoved = dash.lastSeen = 100, dash.worlds = 1;
        dash.lo[0] = dash.lo[1] = dash.lo[2] = -0.2f, dash.hi[0] = dash.hi[1] = dash.hi[2] = 0.2f;
        dash.place[2] = 0.7f;
        meshes[1] = dash;
        mv::ObjMesh car = dash;
        car.place[0] = 2.5f, car.place[2] = 3;
        meshes[2] = car;
        const std::vector<uint64_t> slots = {1, 2};
        const float cam[3] = {0, 0, 0}, fwd[3] = {0, 0, 1};
        const mv::ObjPlan rule = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160, 1.5f);
        gate("volume_cockpit_rule", rule.v.size() == 1 && rule.inCockpit == 1,
             "a dash 0.7 m away and a car 3.9 m away, the cockpit 1.5 m: volumes " + std::to_string(rule.v.size()) +
                 ", in the cockpit " + std::to_string(rule.inCockpit));
        const mv::ObjPlan own = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160, 0.0f);
        control("volume_cockpit_rule", own.v.size() == 2,
                "our own parts as volumes: volumes " + std::to_string(own.v.size()));
    }
}

// ---- The whole-car box's floor and two boxes overlapping, on a CPU scene: a chase camera, a car tilted on a road
// with a kerb, a crest or a dip; the car's bounds floor above or below its tyres' contact. Each pixel: its surface
// (the car's body and wheels, or the road) against the oriented volume (the bounds with the floor cut and margin).
struct Pose3 {
    float r[3][3];  // the car's axes in the world (rows: x side, y up, z ahead)
    float t[3];
};
Pose3 pose3(float yawDeg, float pitchDeg, float rollDeg, float x, float y, float z) {
    const float a = yawDeg * 0.0174533f, p = pitchDeg * 0.0174533f, q = rollDeg * 0.0174533f;
    // (roll about z, then pitch about x, then yaw about y)
    const float cz = std::cos(q), sz = std::sin(q), cx = std::cos(p), sx = std::sin(p), cy = std::cos(a),
                sy = std::sin(a);
    const float rz[3][3] = {{cz, sz, 0}, {-sz, cz, 0}, {0, 0, 1}}, rx[3][3] = {{1, 0, 0}, {0, cx, sx}, {0, -sx, cx}},
                ry[3][3] = {{cy, 0, -sy}, {0, 1, 0}, {sy, 0, cy}};
    float t1[3][3];
    Pose3 o{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            t1[i][j] = 0;
            for (int k = 0; k < 3; ++k) t1[i][j] += rz[i][k] * rx[k][j];
        }
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            o.r[i][j] = 0;
            for (int k = 0; k < 3; ++k) o.r[i][j] += t1[i][k] * ry[k][j];
        }
    o.t[0] = x, o.t[1] = y, o.t[2] = z;
    return o;
}
void to_local(const Pose3& p, const float (&w)[3], float (&q)[3]) {  // (the axes orthonormal: the transpose)
    const float d[3] = {w[0] - p.t[0], w[1] - p.t[1], w[2] - p.t[2]};
    for (int i = 0; i < 3; ++i) q[i] = d[0] * p.r[i][0] + d[1] * p.r[i][1] + d[2] * p.r[i][2];
}
float slab(const float (&o)[3], const float (&d)[3], const float* lo, const float* hi) {
    float t0 = 0, t1 = 1e30f;
    for (int k = 0; k < 3; ++k) {
        if (std::fabs(d[k]) < 1e-9f) {
            if (o[k] < lo[k] || o[k] > hi[k]) return -1;
            continue;
        }
        float a = (lo[k] - o[k]) / d[k], c = (hi[k] - o[k]) / d[k];
        if (a > c) std::swap(a, c);
        t0 = std::max(t0, a), t1 = std::min(t1, c);
    }
    return t0 <= t1 && t0 > 0 ? t0 : -1;
}
struct TiltCar {
    Pose3 pose;
    float len, wid, hgt;  // its bounds (whole car), the floor at `floor` (its tyres' contact at 0)
    float floor;
};
// The car's surface in its own space: a body from 0.15 m up, four wheels down to the contact.
float hit_car(const TiltCar& c, const float (&ow)[3], const float (&dw)[3]) {
    float o[3], d[3], zero[3] = {0, 0, 0}, dz[3];
    to_local(c.pose, ow, o);
    Pose3 rot = c.pose;
    rot.t[0] = rot.t[1] = rot.t[2] = 0;
    to_local(rot, dw, d);
    (void)zero, (void)dz;
    float best = -1;
    const float blo[3] = {-c.wid / 2 + 0.05f, 0.15f, -c.len / 2}, bhi[3] = {c.wid / 2 - 0.05f, c.hgt, c.len / 2};
    const float t = slab(o, d, blo, bhi);
    if (t > 0) best = t;
    for (float sx : {-1.0f, 1.0f})
        for (float sz : {-1.0f, 1.0f}) {
            const float wlo[3] = {sx * (c.wid / 2 - 0.15f) - 0.15f, 0, sz * c.len * 0.3f - 0.34f};
            const float whi[3] = {sx * (c.wid / 2 - 0.15f) + 0.15f, 0.68f, sz * c.len * 0.3f + 0.34f};
            const float tw = slab(o, d, wlo, whi);
            if (tw > 0 && (best < 0 || tw < best)) best = tw;
        }
    return best;
}
bool in_volume(const TiltCar& c, const float (&w)[3], float cut) {
    float q[3];
    to_local(c.pose, w, q);
    const float m = mv::kObjVolumeMargin;
    return std::fabs(q[0]) <= c.wid / 2 + m && q[1] >= c.floor + cut && q[1] <= c.hgt + m &&
           std::fabs(q[2]) <= c.len / 2 + m;
}
float volume_size(const TiltCar& c) {
    return c.len * c.wid * c.hgt;
}
// The road's height at (x, z): flat, a kerb 8 cm high under x 0.6-2 m, a crest or a dip over the car.
float road_y(int kind, float x, float z) {
    if (kind == 1) return x > 0.6f && x < 2.0f ? 0.08f : 0.0f;
    if (kind == 2) return -0.004f * (z - 10) * (z - 10);
    if (kind == 3) return 0.004f * (z - 10) * (z - 10);
    return 0;
}
float hit_road(int kind, const float (&o)[3], const float (&d)[3]) {
    if (d[1] >= 0 && o[1] > 0.1f) return -1;  // (up and above every road here: none)
    float prev = 0;
    for (float t = 0.1f; t < 40; t += 0.08f) {
        const float y = o[1] + t * d[1], x = o[0] + t * d[0], z = o[2] + t * d[2];
        if (y <= road_y(kind, x, z)) {
            float lo = prev, hi = t;
            for (int i = 0; i < 20; ++i) {
                const float m = 0.5f * (lo + hi);
                (o[1] + m * d[1] <= road_y(kind, o[0] + m * d[0], o[2] + m * d[2]) ? hi : lo) = m;
            }
            return hi;
        }
        prev = t;
    }
    return -1;
}
struct FloorShare {
    uint32_t volPx = 0, roadIn = 0, carPx = 0, carIn = 0, wrongCar = 0;
};
// A chase camera 6 m behind the first car, 1.5 m up; `cars` on road `kind`; each pixel to the smallest volume holding
// its point (apply's rule).
FloorShare measure_floor(const std::vector<TiltCar>& cars, int kind, float cut) {
    FloorShare s;
    const int W = 160, H = 100;
    const float o[3] = {cars[0].pose.t[0], 1.5f, cars[0].pose.t[2] - 6};
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            float d[3] = {(x + 0.5f) / W * 2 - 1, (1 - (y + 0.5f) / H * 2) * H / W - 0.15f, 1};
            const float n = std::sqrt(d[0] * d[0] + d[1] * d[1] + 1);
            for (float& v : d) v /= n;
            float best = 1e30f;
            int car = -1;
            for (size_t i = 0; i < cars.size(); ++i) {
                const float t = hit_car(cars[i], o, d);
                if (t > 0 && t < best) best = t, car = static_cast<int>(i);
            }
            const float tr = hit_road(kind, o, d);
            if (tr > 0 && tr < best) best = tr, car = -1;
            if (best >= 1e29f) continue;
            const float p[3] = {o[0] + best * d[0], o[1] + best * d[1], o[2] + best * d[2]};
            int got = -1;
            float smallest = 1e30f;
            for (size_t i = 0; i < cars.size(); ++i)
                if (in_volume(cars[i], p, cut) && volume_size(cars[i]) < smallest)
                    smallest = volume_size(cars[i]), got = static_cast<int>(i);
            if (got >= 0) ++s.volPx;
            if (car < 0) {
                s.roadIn += got >= 0 ? 1 : 0;
            } else {
                ++s.carPx;
                s.carIn += got == car ? 1 : 0, s.wrongCar += got >= 0 && got != car ? 1 : 0;
            }
        }
    return s;
}
// A car's jump limit: the speed over the frame's time. A formula car at 90 m/s at 22 frames a second is kept, a 25 m
// jump at 60 is refused; the control is the core's default for a 4.7 m box (10 radii, about 25 m), which keeps it.
void move_limit() {
    const float slow = mv::obj_max_move(1.0f / 22), fast = mv::obj_max_move(1.0f / 60);
    const float stall = mv::obj_max_move(1.0f), nan = mv::obj_max_move(NAN);
    char line[256];
    std::snprintf(line, sizeof(line),
                  "at 22 fps %.2f m (90 m/s needs 4.09), at 60 fps %.2f m (a 25 m jump), a 1 s stall %.2f m, no "
                  "time %.2f m",
                  slow, fast, stall, nan);
    gate("move_limit", slow >= 90.0f / 22 && fast < 25 && stall <= 12.01f && nan <= 12.01f, line);
    const float defaultLimit = 10 * 0.5f * std::sqrt(2.37f * 2.37f + 1.86f * 1.86f + 4.73f * 4.73f);
    std::snprintf(line, sizeof(line), "the core's default for a GT3 box: %.1f m a frame", defaultLimit);
    control("move_limit", !(defaultLimit < 25), line);
}

// The resolve's current block x inverse block judged against the rounding its float inputs hold: a camera's
// view-projection (row vectors, reversed depth, off-centre) stored as floats, its inverse made in double and stored as
// floats, as a game's are. At the origin, 1.2, 5 and 15 km: the right block passes; the frame before's at speed (90
// frames a second), the other eye's (6.4 cm) and a moved row fail, each with how far it lies from the limit (x the
// limit; 1 at it). Control: the fixed 1e-3 limit tried before refuses the right block far out.
struct VpPair {
    float inv[16], cur[16];
};
VpPair vp_at(double x, double z, double yawDeg, bool floatInverse = false) {
    const double a = yawDeg * 3.14159265358979 / 180, c = std::cos(a), s = std::sin(a);
    double view[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1};  // (rows: the camera's axes transposed)
    const double t[3] = {x, 1.2, z};
    for (int j = 0; j < 3; ++j) view[12 + j] = -(t[0] * view[j] + t[1] * view[4 + j] + t[2] * view[8 + j]);
    const double n = 0.05, sx = 1 / 1.25, sy = 1 / 1.05;
    const double proj[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0.1, -0.02, 0, 1, 0, 0, n, 0};
    double m[16] = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) m[i * 4 + j] += view[i * 4 + k] * proj[k * 4 + j];
    double aug[4][8] = {};  // (the inverse in double: Gauss-Jordan)
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) aug[i][j] = m[i * 4 + j], aug[i][4 + j] = i == j ? 1 : 0;
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        for (int r = col + 1; r < 4; ++r)
            if (std::fabs(aug[r][col]) > std::fabs(aug[piv][col])) piv = r;
        for (int j = 0; j < 8; ++j) std::swap(aug[col][j], aug[piv][j]);
        const double d = aug[col][col];
        for (int j = 0; j < 8; ++j) aug[col][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != col) {
                const double f = aug[r][col];
                for (int j = 0; j < 8; ++j) aug[r][j] -= f * aug[col][j];
            }
    }
    VpPair v;
    for (int i = 0; i < 16; ++i)
        v.cur[i] = static_cast<float>(m[i]), v.inv[i] = static_cast<float>(aug[i / 4][4 + i % 4]);
    if (floatInverse) {  // (the inverse made in float, as a game may: more rounding than storage alone)
        float g[4][8] = {};
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) g[i][j] = v.cur[i * 4 + j], g[i][4 + j] = i == j ? 1.0f : 0.0f;
        for (int col = 0; col < 4; ++col) {
            int piv = col;
            for (int r = col + 1; r < 4; ++r)
                if (std::fabs(g[r][col]) > std::fabs(g[piv][col])) piv = r;
            for (int j = 0; j < 8; ++j) std::swap(g[col][j], g[piv][j]);
            const float d = g[col][col];
            for (int j = 0; j < 8; ++j) g[col][j] /= d;
            for (int r = 0; r < 4; ++r)
                if (r != col) {
                    const float f = g[r][col];
                    for (int j = 0; j < 8; ++j) g[r][j] -= f * g[col][j];
                }
        }
        for (int i = 0; i < 16; ++i) v.inv[i] = g[i / 4][4 + i % 4];
    }
    return v;
}
// The rows of one slot as the route lays them: a 16-byte header, then 32 rows; the inverse block at `inverseRow`, the
// current block after it, the previous block after that.
std::vector<float> route_slot(const VpPair& now, const float* previous, uint32_t inverseRow) {
    std::vector<float> s(4 + 32 * 4, 0.0f);
    std::memcpy(&s[4 + 4 * inverseRow], now.inv, 64);
    std::memcpy(&s[4 + 4 * (inverseRow + 4)], now.cur, 64);
    std::memcpy(&s[4 + 4 * (inverseRow + 8)], previous, 64);
    return s;
}
// check_rows with the route's rows: the right block taken, the frame before's at speed refused; at 1.2 km an inverse
// made in float leaves the right block over the old fixed 1e-3 (the control: that limit refuses it).
void check_rows_route() {
    std::string line;
    bool ok = true;
    double worst12 = 0;
    for (double dist : {0.0, 1200.0}) {
        const double x = dist * 0.6, z = dist * 0.8, yaw = 37;
        const VpPair now = vp_at(x, z, yaw, true);
        double w = 0;
        mv::obj_current_check(now.inv, now.cur, nullptr, &w);
        if (dist > 0) worst12 = w;
        const bool right = mv::object_volumes_check_rows_for_tests(route_slot(now, now.cur, 3).data(), 3);
        bool refusedAll = true;
        for (double mps : {10.0, 90.0}) {
            const double step = mps / 90, sa = std::sin(yaw * 3.14159265358979 / 180),
                         ca = std::cos(yaw * 3.14159265358979 / 180);
            VpPair stale = now;  // (the current block left as the frame before's)
            std::memcpy(stale.cur, vp_at(x - step * sa, z - step * ca, yaw, true).cur, 64);
            const std::vector<float> slot = route_slot(stale, now.cur, 3);
            refusedAll = refusedAll && !mv::object_volumes_check_rows_for_tests(slot.data(), 3);
        }
        ok = ok && right && refusedAll;
        char t[200];
        std::snprintf(t, sizeof(t),
                      "%s%.0f m: the right block %s (residual %.2g), the frame before at 10 and 90 m/s %s",
                      line.empty() ? "" : "; ", dist, right ? "taken" : "REFUSED", w,
                      refusedAll ? "refused" : "TAKEN");
        line += t;
    }
    gate("check_rows_route", ok && worst12 > 1e-3, line + " (at 1.2 km over the old 1e-3: " +
                                                     std::string(worst12 > 1e-3 ? "yes" : "no") + ")");
    control("check_rows_route", worst12 >= 1e-3,
            "the fixed 1e-3 limit tried before on the right block at 1.2 km (residual " + std::to_string(worst12) +
                "): refused");
}
// The dump's label: the picture's own multiview frame, also with the core's counter run ahead (a late presenter);
// the counter only for a picture that holds copies. Control: the label before (the counter + 1).
void dump_label() {
    const uint64_t was = mv::impl::frames.load();
    mv::impl::frames.store(500);  // (the presenter late: the counter two frames past the picture's 498)
    uint32_t counter = 0;
    const uint32_t own = mv::object_motion_dump(9001, 498, &counter);
    const uint32_t copies = mv::object_motion_dump(9002, 0);
    mv::impl::frames.store(was);
    gate("dump_label", own == 498 && copies == 500 && counter == 500,
         "the picture's frame 498 with the counter at " + std::to_string(counter) + ": labelled " +
             std::to_string(own) + "; a picture of copies labelled " + std::to_string(copies) + " (the counter)");
    control("dump_label", counter + 1 != 498, "the label before (the counter + 1): " + std::to_string(counter + 1));
}
// One road height per object: a car of a body at the floor (-5 cm), a side skirt starting 4 cm above it, a rear
// wing 0.8 m up and a plank wholly under the height, each its own group (the per-part level). The body and the skirt
// raised to the same height (lowest + kObjFloorCut, the margin added back later), the wing whole, the plank dropped.
// Controls: the rule before (every volume cut by its own floor) cuts the wing; the 3 cm threshold rule leaves the
// skirt's floor under the road height.
void raised_part() {
    std::unordered_map<uint64_t, mv::ObjMesh> meshes;
    std::vector<uint64_t> slots;
    const float los[4][3] = {
        {-1, -0.05f, -2.3f}, {-1.1f, -0.01f, -1.5f}, {-0.8f, -0.05f, -0.2f}, {-0.5f, -0.05f, 1.0f}};
    const float his[4][3] = {{1, 1.2f, 2.3f}, {-1.0f, 0.3f, 1.5f}, {0.8f, 0.05f, 0.2f}, {0.5f, 0.0f, 1.5f}};
    const float ys[4] = {0, 0, 0.85f, 0};
    for (int part = 0; part < 4; ++part) {
        mv::ObjMesh m;
        m.bounds = true, m.lastMoved = m.lastSeen = 100;
        for (int k = 0; k < 3; ++k) m.lo[k] = los[part][k], m.hi[k] = his[part][k];
        m.place[2] = 10, m.place[1] = ys[part];
        m.world.m[0][0] = m.world.m[1][1] = m.world.m[2][2] = m.world.m[3][3] = 1;
        m.world.m[3][1] = ys[part], m.world.m[3][2] = 10;
        m.group = 77 + static_cast<uint64_t>(part), m.object = 1;
        meshes[500 + static_cast<uint64_t>(part)] = m, slots.push_back(500 + static_cast<uint64_t>(part));
    }
    const float cam[3] = {}, fwd[3] = {0, 0, 1};
    const mv::ObjPlan plan = mv::obj_plan(slots, meshes, 101, 60, cam, fwd, 256, 160);
    float lo[4] = {9, 9, 9, 9};
    for (const mv::ObjPlanVolume& v : plan.v) lo[v.slot] = v.lo[1];
    const float height = -0.05f + mv::kObjFloorCut;  // (the object's road height, world y)
    const float want = height + mv::kObjVolumeMargin;  // (the box's floor before the margin is added back)
    const bool ok = plan.v.size() == 3 && std::fabs(lo[0] - want) < 1e-5f && std::fabs(lo[1] - want) < 1e-5f &&
                    lo[2] == -0.05f && lo[3] == 9 && plan.belowDropped == 1 && plan.raisedKept == 1;
    char t[300];
    std::snprintf(t, sizeof(t),
                  "the road height %.3f m: body floor %.3f, skirt (4 cm up) %.3f (both %.3f wanted, the margin added "
                  "back later), wing %.3f (whole), plank under the height %s",
                  height, lo[0], lo[1], want, lo[2], lo[3] == 9 ? "dropped" : "KEPT");
    gate("raised_part", ok, t);
    float wl[3] = {-0.8f, -0.05f, -0.2f}, wh[3] = {0.8f, 0.05f, 0.2f};
    mv::obj_floor_cut(meshes[502].world, wl, wh);
    control("raised_part", wl[1] != -0.05f,
            "the rule before (every volume cut): the wing's floor " + std::to_string(wl[1]));
    // (the threshold rule: a volume cut only when its floor lies within 3 cm of the lowest; the skirt 4 cm up kept
    // whole, so its floor stays under the road height with road in its box)
    const float skirtFloor = -0.01f, lowest = -0.05f;
    const bool thresholdCuts = skirtFloor <= lowest + 0.03f;
    control("raised_part", !thresholdCuts && skirtFloor < height,
            "the 3 cm threshold rule: the skirt " + std::string(thresholdCuts ? "cut" : "kept whole") +
                ", its floor " + std::to_string(skirtFloor) + " under the road height " + std::to_string(height));
}
void current_block_rounding() {
    std::string line;
    bool ok = true;
    double rightAt15 = 0;
    const double yaw = 37, ca = std::cos(yaw * 3.14159265358979 / 180), sa = std::sin(yaw * 3.14159265358979 / 180);
    for (double dist : {0.0, 1200.0, 5000.0, 15000.0}) {
        const double x = dist * 0.6, z = dist * 0.8;
        const VpPair now = vp_at(x, z, yaw);
        double right = 0, w = 0;
        const bool pass = mv::obj_current_check(now.inv, now.cur, &right, &w);
        if (dist == 15000.0) rightAt15 = w;
        double refusedFrom = -1;  // (the slowest speed whose frame-before block is refused)
        std::string speeds;
        for (double mps : {0.01, 0.05, 0.2, 1.0, 10.0, 90.0}) {
            const double step = mps / 90;  // (along the camera's forward: +z of its axes)
            const VpPair before = vp_at(x - step * sa, z - step * ca, yaw);
            double r = 0;
            const bool taken = mv::obj_current_check(now.inv, before.cur, &r);
            char t[64];
            std::snprintf(t, sizeof(t), " %.2g m/s %.3g", mps, r);
            speeds += t;
            if (!taken && refusedFrom < 0) refusedFrom = mps;
            // (refused from 10 m/s at every distance, from 1 m/s within 1.2 km; slower ones said, not hidden: at
            // 15 km a 1 m/s step, 1.1 cm, lies inside the rounding the inputs hold)
            if (mps >= 10.0 || (mps >= 1.0 && dist <= 1200.0)) ok = ok && !taken;
        }
        const VpPair other = vp_at(x + 0.064 * ca, z - 0.064 * sa, yaw);  // (6.4 cm along the camera's right)
        double ro = 0, rr = 0;
        const bool otherTaken = mv::obj_current_check(now.inv, other.cur, &ro);
        float moved[16];
        std::memcpy(moved, now.cur, sizeof(moved));
        for (int j = 0; j < 4; ++j) std::swap(moved[4 + j], moved[8 + j]);
        const bool movedTaken = mv::obj_current_check(now.inv, moved, &rr);
        ok = ok && pass && !otherTaken && !movedTaken;
        char t[480];
        std::snprintf(t, sizeof(t),
                      "%s%.0f m: right %.3g of the limit (residual %.2g); the frame before at%s x the limit (refused "
                      "from %.2g m/s); the other eye %.3g x; a moved row %.3g x",
                      line.empty() ? "" : "; ", dist, right, w, speeds.c_str(), refusedFrom, ro, rr);
        line += t;
    }
    gate("current_block_rounding", ok, line);
    char t[160];
    std::snprintf(t, sizeof(t), "the fixed 1e-3 limit at 15 km: the right block's residual %.3g: %s", rightAt15,
                  rightAt15 >= 1e-3 ? "refused" : "taken");
    control("current_block_rounding", rightAt15 >= 1e-3, t);
}

// The D3D12 volumes' two per-view lines over a minute at 90 frames a second (simulated clock), the move limit
// following the frame time every frame and the late probe's pairing coming and going: a handful of lines, the first at
// once and a real change of the form at once (or within its second). Control: the rule before (log each change of the
// form's text with its limit) logs nearly every frame.
void volume_line_gate() {
    simqvfr::vectors::VolumeInputBase vi;
    vi.offset = 0, vi.stride = 256, vi.columnMajor = true, vi.beforeHanded = true;
    simqvfr::vectors::LineGate form, late;
    std::string before;
    uint32_t formLines = 0, lateLines = 0, oldLines = 0, firstAt = 0, changeLoggedAfter = 0;
    for (uint32_t f = 0; f < 5400; ++f) {
        const unsigned long long ms = 1000 + f * 11ull;
        vi.maxMove = 5.0f + 0.01f * static_cast<float>(f % 37);  // (the limit follows the frame time)
        if (f == 3000) vi.beforeHanded = false;                   // (a real change of the form)
        const std::string text = simqvfr::vectors::volume_form_key(vi, true);
        if (text != before) ++oldLines, before = text;
        const uint64_t state = simqvfr::vectors::volume_state_sig(vi, true);
        if (simqvfr::vectors::line_due(form, state, ms)) {
            ++formLines;
            if (f == 0) firstAt = 1;
            if (f >= 3000 && !changeLoggedAfter) changeLoggedAfter = f - 2999;
        }
        simqvfr::vectors::LateCounts c;
        c.paired = (f & 1) ? 3 : 0, c.unpaired = (f & 1) ? 0 : 3;  // (group ids alternating: pairs come and go)
        if (simqvfr::vectors::line_due(late, simqvfr::vectors::late_sig(state, c), ms)) ++lateLines;
    }
    char t[300];
    std::snprintf(t, sizeof(t),
                  "5400 frames (60 s): the volumes line %u times (the first at once %s, the form's change after %u "
                  "frames), the late line %u times (at most one a second: 61)",
                  formLines, firstAt ? "yes" : "no", changeLoggedAfter, lateLines);
    gate("volume_line_gate", formLines == 2 && firstAt && changeLoggedAfter == 1 && lateLines <= 61, t);
    std::snprintf(t, sizeof(t), "the rule before: the volumes line %u times in 5400 frames", oldLines);
    control("volume_line_gate", oldLines > 1000, t);
}

void floor_and_overlap() {
    // The floor: a GT3-sized car (4.73 x 2.37 x 1.86) tilted 0-3 degrees, on flat road, a kerb, a crest, a dip; its
    // bounds floor 8 cm below to 8 cm above its tyres' contact. Road share of the volume and car share caught, with
    // the floor cut; control: no cut.
    const char* roads[] = {"flat", "a kerb", "a crest", "a dip"};
    float worstRoad = 0, worstCar = 1, worstRoadNoCut = 0, sumRoad = 0, sumRoadNoCut = 0;
    for (int kind = 0; kind < 4; ++kind)
        for (float tilt : {0.0f, 3.0f})
            for (float floorOff : {-0.08f, 0.0f, 0.08f}) {
                TiltCar c{pose3(0, tilt, tilt * 0.7f, 0, road_y(kind, 0, 10), 10), 4.73f, 2.37f, 1.86f, floorOff};
                const FloorShare s = measure_floor({c}, kind, mv::kObjFloorCut);
                const FloorShare n = measure_floor({c}, kind, 0.0f);
                const float road = s.volPx ? static_cast<float>(s.roadIn) / s.volPx : 0;
                const float carShare = s.carPx ? static_cast<float>(s.carIn) / s.carPx : 1;
                const float roadNo = n.volPx ? static_cast<float>(n.roadIn) / n.volPx : 0;
                worstRoad = std::max(worstRoad, road), worstCar = std::min(worstCar, carShare);
                worstRoadNoCut = std::max(worstRoadNoCut, roadNo), sumRoad += road, sumRoadNoCut += roadNo;
                std::printf(
                    "object motion floor: %s, tilt %.1f deg, bounds floor %+.0f cm: road %.1f%% of the volume "
                    "(no cut %.1f%%), the car caught %.1f%%\n",
                    roads[kind], tilt, floorOff * 100, 100 * road, 100 * roadNo, 100 * carShare);
            }
    gate("floor_cut", worstRoad <= 0.10f && worstCar >= 0.90f,
         "every road, tilt and bounds floor: road up to " + std::to_string(100 * worstRoad) +
             "% of the volume, the car caught at least " + std::to_string(100 * worstCar) + "% (the lines above)");
    control("floor_cut", sumRoadNoCut > sumRoad,
            "no floor cut: road up to " + std::to_string(100 * worstRoadNoCut) + "%, over all cases " +
                std::to_string(100 * sumRoadNoCut) + " against " + std::to_string(100 * sumRoad) + " (summed shares)");
    // Measured on ACE (start 18): the bounds floor 3.4 to 6 cm under the road. The 8 cm cut leaves no road and the
    // whole car; 5 cm leaves road under the 6 cm case (the control).
    {
        float road8 = 0, car8 = 1, road5 = 0;
        for (float off : {-0.034f, -0.06f}) {
            TiltCar c{pose3(0, 0, 0, 0, road_y(0, 0, 10), 10), 4.73f, 2.37f, 1.86f, off};
            const FloorShare s8 = measure_floor({c}, 0, mv::kObjFloorCut), s5 = measure_floor({c}, 0, 0.05f);
            road8 = std::max(road8, s8.volPx ? static_cast<float>(s8.roadIn) / s8.volPx : 0.0f);
            car8 = std::min(car8, s8.carPx ? static_cast<float>(s8.carIn) / s8.carPx : 1.0f);
            road5 = std::max(road5, s5.volPx ? static_cast<float>(s5.roadIn) / s5.volPx : 0.0f);
        }
        gate("floor_measured", road8 <= 0.001f && car8 >= 0.99f,
             "bounds floor 3.4 and 6 cm under the road, the 8 cm cut: road " + std::to_string(100 * road8) +
                 "% of the volume, the car caught " + std::to_string(100 * car8) + "%");
        control("floor_measured", road5 > 0.01f, "a 5 cm cut: road " + std::to_string(100 * road5) + "% of the volume");
    }
    // Two boxes touching at an angle: an SF-25 (5.62 x 2.00 x 1.93) and a G 63 (4.86 x 2.19 x 1.99) side by side,
    // the G 63 yawed 8 degrees into the gap; a car close behind another. Pixels of one car taken by the other's
    // volume (the smaller wins, apply's rule).
    {
        TiltCar sf{pose3(0, 0, 0, 0, 0, 10), 5.62f, 2.00f, 1.93f, 0},
            g63{pose3(-8, 0, 0, 2.15f, 0, 10.5f), 4.86f, 2.19f, 1.99f, 0};
        const FloorShare side = measure_floor({sf, g63}, 0, mv::kObjFloorCut);
        TiltCar back{pose3(0, 0, 0, 0, 0, 15.3f), 5.62f, 2.00f, 1.93f, 0};
        const FloorShare behind = measure_floor({sf, back}, 0, mv::kObjFloorCut);
        std::printf(
            "object motion overlap: side by side at 8 deg: car pixels %u, taken by the other car %u (%.2f%%); a "
            "car 0.3 m behind: car pixels %u, taken by the other %u (%.2f%%)\n",
            side.carPx, side.wrongCar, side.carPx ? 100.0 * side.wrongCar / side.carPx : 0.0, behind.carPx,
            behind.wrongCar, behind.carPx ? 100.0 * behind.wrongCar / behind.carPx : 0.0);
        gate("box_overlap", side.wrongCar * 100 <= side.carPx * 5 && behind.wrongCar * 100 <= behind.carPx * 5,
             "pixels taken by the other car's box: side by side " + std::to_string(side.wrongCar) + " of " +
                 std::to_string(side.carPx) + ", behind " + std::to_string(behind.wrongCar) + " of " +
                 std::to_string(behind.carPx) + " (bound 5%)");
        TiltCar deep{pose3(-8, 0, 0, 0.5f, 0, 9.0f), 4.86f, 2.19f, 1.99f,
                     0};  // (control: boxes well inside each other)
        const FloorShare into = measure_floor({sf, deep}, 0, mv::kObjFloorCut);
        control("box_overlap", into.wrongCar > side.wrongCar,
                "boxes 1.6 m into each other: taken by the other " + std::to_string(into.wrongCar));
    }
}

void volume_rules() {
    floor_and_overlap();
    current_block_rounding();
    check_rows_route();
    dump_label();
    raised_part();
    volume_line_gate();
    move_limit();
    review_rules();
    loose_boxes();
    spin_and_budget();
    // A wheel's bounds: a cylinder about its narrow axis; a body's: a box. Control: a 10 m block is no wheel.
    const float wlo[3] = {-0.33f, -0.33f, -0.12f}, whi[3] = {0.33f, 0.33f, 0.12f};
    const float blo[3] = {-1.0f, -0.65f, -2.3f}, bhi[3] = {1.0f, 0.65f, 2.3f};
    const mv::ObjVolumeShape w = mv::obj_volume_shape(wlo, whi, true), body = mv::obj_volume_shape(blo, bhi);
    gate("volume_shape",
         w.shape == SQVFR_VOLUME_CYLINDER && w.axis[2] == 1 && w.extents[0] >= 0.33f &&
             std::fabs(w.extents[1] - (0.12f + mv::kObjVolumeMargin)) < 1e-5f && body.shape == SQVFR_VOLUME_BOX &&
             std::fabs(body.extents[2] - (2.3f + mv::kObjVolumeMargin)) < 1e-5f,
         "wheel: shape " + std::to_string(w.shape) + " radius " + std::to_string(w.extents[0]) + " half width " +
             std::to_string(w.extents[1]) + "; body: shape " + std::to_string(body.shape));
    // A neighbour 2.5 m beside us at our speed and at +-2 m/s (60 m/s, 45 frames a second): moving, a candidate like
    // any (no rule for our own car's parts); control: the rule tried before (moving within 5% and 5 mm of the camera,
    // within 4 m: left out) drops all three.
    {
        const auto oldRule = [](const float (&moved)[3], const float (&cam)[3], float dist) {
            float d = 0, c = 0;
            for (int k = 0; k < 3; ++k) d += (moved[k] - cam[k]) * (moved[k] - cam[k]), c += cam[k] * cam[k];
            return dist < 4.0f && std::sqrt(d) <= 0.05f * std::sqrt(c) + 0.005f;
        };
        const float cam[3] = {0, 0, 60.0f / 45}, same[3] = {0, 0, 60.0f / 45}, faster[3] = {0, 0, 62.0f / 45},
                    slower[3] = {0, 0, 58.0f / 45};
        std::unordered_map<uint64_t, mv::ObjMesh> nb;
        std::vector<uint64_t> nbSlots;
        for (uint32_t i = 0; i < 3; ++i) {
            mv::ObjMesh m;
            m.bounds = true, m.lo[0] = -1, m.lo[1] = -0.65f, m.lo[2] = -2.3f, m.hi[0] = 1, m.hi[1] = 0.65f;
            m.hi[2] = 2.3f, m.place[0] = 2.5f, m.lastMoved = m.lastSeen = 100;
            nb[50 + i] = m, nbSlots.push_back(50 + i);
        }
        const float zero[3] = {};
        const size_t taken = mv::obj_pick(nbSlots, nb, 101, 60, zero, 256).size();
        gate("volume_neighbour", taken == 3,
             "a car 2.5 m beside us at our speed, 2 m/s faster and slower: taken " + std::to_string(taken) + " of 3");
        control("volume_neighbour",
                oldRule(same, cam, 2.5f) && oldRule(faster, cam, 2.5f) && oldRule(slower, cam, 2.5f),
                "the rule tried before (moving within 5% and 5 mm of the camera, within 4 m) drops all three");
    }
    // The space: static worlds kept while the camera moved fit; control: shifting together (camera-relative).
    mv::ObjSpace kept{}, shifting{};
    kept.statics = 100, kept.same = 100, shifting.statics = 100, shifting.shifted = 100;
    gate("volume_space", mv::obj_space_refusal(kept, 0.5f, 1000, 30) == nullptr,
         "100 statics kept, 30 of 1000 draws moving, the camera moved 0.5: fit");
    control("volume_space",
            mv::obj_space_refusal(shifting, 0.5f) != nullptr && mv::obj_space_refusal(kept, 0.0f) != nullptr &&
                mv::obj_space_refusal(mv::ObjSpace{}, 0.5f, 1000, 1000) != nullptr,
            "100 statics shifting together: refused; the camera not moved: not proven; every draw moving with the "
            "camera: refused");
    const float glo[3] = {-5, -5, -5}, ghi[3] = {5, 5, 5};
    control(
        "volume_shape", mv::obj_volume_shape(glo, ghi).shape != SQVFR_VOLUME_CYLINDER,
        "a 10 m block not seen spinning taken as a cylinder: " + std::to_string(mv::obj_volume_shape(glo, ghi).shape));
    // More than 256 moving parts: 256 taken, the nearest first; control: parts that never moved aren't taken.
    std::unordered_map<uint64_t, mv::ObjMesh> meshes;
    std::vector<uint64_t> slots;
    for (uint32_t i = 0; i < 400; ++i) {
        mv::ObjMesh m;
        m.bounds = true, m.lo[0] = m.lo[1] = m.lo[2] = -1, m.hi[0] = m.hi[1] = m.hi[2] = 1;
        m.place[2] = 5.0f + static_cast<float>(i);  // (slot i at 5 + i metres)
        m.lastMoved = i < 390 ? 100 : 0, m.lastSeen = 100;
        meshes[1000 + i] = m;
        slots.push_back(1000 + i);
    }
    const float cam[3] = {};
    const std::vector<uint32_t> pick = mv::obj_pick(slots, meshes, 101, 60, cam, SQVFR_VECTORS_MAX_VOLUMES);
    bool nearest = pick.size() == 256;
    for (size_t i = 0; nearest && i < pick.size(); ++i) nearest = pick[i] == i;
    gate("volume_pick", nearest,
         "400 parts, 390 moving: taken " + std::to_string(pick.size()) + ", nearest first " + (nearest ? "yes" : "no"));
    uint32_t stillTaken = 0;
    for (uint32_t s : mv::obj_pick(slots, meshes, 101, 60, cam, 400)) stillTaken += s >= 390 ? 1 : 0;
    const std::vector<uint32_t> late = mv::obj_pick(slots, meshes, 100 + 61, 60, cam, 400);
    control("volume_pick", stillTaken == 0 && late.empty(),
            "parts that never moved taken " + std::to_string(stillTaken) + ", parts last moved 61 frames ago taken " +
                std::to_string(late.size()));
}

struct FakeApply {
    uint32_t calls = 0, count = 0, most = 0;
    bool shapeOk = true;
    std::string why;
};
FakeApply fake;
ComPtr<ID3D12Resource> volRows;
ComPtr<ID3D12GraphicsCommandList> volList;
ComPtr<ID3D12CommandAllocator> volAl;
bool volCurrentWrong = false;

bool fake_apply(const char*, const SqvfrVectorsView& in, const simqvfr::d3d12_volumes::Target& t,
                simqvfr::d3d12_volumes::Result* r) {
    ++fake.calls;
    fake.count = in.volumeCount, fake.most = std::max(fake.most, in.volumeCount);
    const auto bad = [&](const char* w) { fake.shapeOk = false, fake.why = w; };
    if (in.volumeBuffer != in.volumeBufferBefore || in.volumeOffset != 0 || t.volumeOffsetBefore != 64 ||
        in.volumeStride != 256)
        bad("the matrices' place (one block: world +0, prevWorld +64, 256 a draw)");
    if (in.cameraBuffer != volRows.Get() || in.viewOffset != mv::kMvvRowsBytes ||
        t.viewOffsetBefore != mv::kMvvRowsBytes)
        bad("the camera's view (our identity after the slots)");
    if (in.volumeCount > SQVFR_VECTORS_MAX_VOLUMES || in.headBoxOn || in.projectionForward != 1)
        bad("more than 256, or a head box (our own car's parts are volumes like any), or no forward");
    if (t.motionState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) bad("the motion's state");
    r->taken = static_cast<int32_t>(in.volumeCount), r->drawn = true;
    return true;
}

// The rows of both parities: an inverse block (rows 3-6) and its inverse (7-10), the previous (11-14).
void mul44(const float* a, const float* m, float* out) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += a[i * 4 + k] * m[k * 4 + j];
            out[i * 4 + j] = v;
        }
}
// A row-vector view-projection with the camera at (0, 0, z) looking along +z (x' = x, y' = y, z' = 0.1, w' = z), and
// its inverse.
void camera_rows(float z, float* vp, float* inv) {
    const float t[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -z, 1};
    const float tInv[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, z, 1};
    const float p[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0.1f, 0};
    const float pInv[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 10, 0, 0, 1, 0};
    mul44(t, p, vp), mul44(pInv, tInv, inv);
}

// The rows of both parities and eyes: the inverse block (rows 3-6), the current block (7-10: the inverse's inverse,
// or not with volCurrentWrong), the previous (11-14), for the camera at camZ (half a metre back the frame before).
void write_rows(Gpu& g) {
    std::vector<float> rows(mv::kMvvRowsBufferBytes / 4, 0.0f);
    float vp[16], inv[16], vpBefore[16], unused[16];
    camera_rows(camZ, vp, inv);
    camera_rows(camZ - 0.5f, vpBefore, unused);
    if (volCurrentWrong) vp[0] *= 3;
    for (uint32_t s = 0; s < 4; ++s) {
        float* r = rows.data() + s * mv::kMvvSlotBytes / 4 + 4;
        std::memcpy(r + 4 * 3, inv, sizeof(inv));
        std::memcpy(r + 4 * 7, vp, sizeof(vp));
        std::memcpy(r + 4 * 11, vpBefore, sizeof(vpBefore));
    }
    std::memcpy(g.mapped + (3ull << 20) + 4096, rows.data(), rows.size() * 4);
    volAl->Reset();
    volList->Reset(volAl.Get(), nullptr);
    volList->CopyBufferRegion(volRows.Get(), 0, g.up.Get(), (3ull << 20) + 4096, mv::kMvvRowsBytes);
    volList->Close();
    ID3D12CommandList* l[] = {volList.Get()};
    g.q->ExecuteCommandLists(1, l);
    g.wait();
}

// The frame's end as msaa_vectors_frame runs it: read-backs in, the next armed, each eye's volumes, the copies.
ComPtr<ID3D12Resource> realMotion, realDepth, realBack;
ComPtr<ID3D12Fence> realFence;
uint64_t realValue = 0;
constexpr int kReal = 64;
// The depth a pixel of the real scene shows (d = 0.1 / view z): the cars' rear faces, else far.
float real_depth(int x, int y, int f) {
    const float nx = (x + 0.5f) / kReal * 2 - 1, ny = 1 - (y + 0.5f) / kReal * 2;
    float best = 1000;
    for (int i = 0; i < 2; ++i) {
        // (1 cm inside the rear face, well inside its sides: the box's own edges are no part of this check)
        const float zc = car_z(i, f) - 2.29f - camera_z(f), cx = i == 0 ? 0.0f : 3.0f;
        const float px = nx * zc, py = ny * zc;
        if (px >= cx - 0.95f && px <= cx + 0.95f && py >= 0.05f && py <= 1.25f) best = std::min(best, zc);
    }
    return 0.1f / best;
}

void volumes_frame_end(Gpu& g) {
    const uint32_t now = static_cast<uint32_t>(mv::impl::frames.load() + 1);
    mv::impl::vol_frame(now, true);
    write_rows(g);    // (this frame's camera, as the resolve leaves it)
    if (realScene) {  // (this frame's depth)
        std::vector<float> dz(kReal * kReal);
        const int f = static_cast<int>(camZ / 0.5f + 0.5f);
        for (int y = 0; y < kReal; ++y)
            for (int x = 0; x < kReal; ++x) dz[y * kReal + x] = real_depth(x, y, f);
        std::memcpy(g.mapped + (3ull << 20) + 65536, dz.data(), dz.size() * 4);
        volAl->Reset();
        volList->Reset(volAl.Get(), nullptr);
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {realDepth.Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COPY_DEST};
        volList->ResourceBarrier(1, &x);
        D3D12_TEXTURE_COPY_LOCATION dst{realDepth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, src{};
        src.pResource = g.up.Get(), src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = {(3ull << 20) + 65536, {DXGI_FORMAT_R32_FLOAT, kReal, kReal, 1, kReal * 4}};
        volList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        volList->ResourceBarrier(1, &x);
        volList->Close();
        ID3D12CommandList* l[] = {volList.Get()};
        g.q->ExecuteCommandLists(1, l);
        g.wait();
    }
    volAl->Reset();
    volList->Reset(volAl.Get(), nullptr);
    for (int e = 0; e < 2; ++e) {
        mv::impl::VolCall c;
        c.list = volList.Get(), c.eye = e, c.now = now, c.motion = g.ib.Get(), c.depth = g.ib.Get(),
        c.rows = volRows.Get();
        if (realScene) {
            if (e) continue;  // (one eye)
            c.motion = realMotion.Get(), c.depth = realDepth.Get(), c.terms[0] = 0, c.terms[1] = 0.1;
            c.fence = realFence.Get(), c.fenceValue = realValue + 1;
        }
        c.rect[2] = c.rect[3] = 64;
        const uint32_t slotAt = (static_cast<uint32_t>(e) * 2 + (now & 1)) * mv::kMvvSlotBytes + 16;
        c.nowOffset = slotAt + 16 * 7, c.beforeOffset = slotAt + 16 * 11, c.identityOffset = mv::kMvvRowsBytes;
        mv::impl::vol_apply(c);
    }
    mv::impl::vol_after(volList.Get(), now, volRows.Get(), mv::kMvvRowsBytes, 3, 0, 0, 0);
    volList->Close();
    ID3D12CommandList* l[] = {volList.Get()};
    g.q->ExecuteCommandLists(1, l);
    if (realScene) g.q->Signal(realFence.Get(), ++realValue);
    mv::impl::vol_submitted(g.q.Get(), now);
}

// The real scene's motion texture read back (render px, R16G16_FLOAT), after the frame's work ran.
std::vector<float> read_motion(Gpu& g) {
    volAl->Reset();
    volList->Reset(volAl.Get(), nullptr);
    D3D12_RESOURCE_BARRIER x{};
    x.Transition = {realMotion.Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE};
    volList->ResourceBarrier(1, &x);
    D3D12_TEXTURE_COPY_LOCATION src{realMotion.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, dst{};
    dst.pResource = realBack.Get(), dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {0, {DXGI_FORMAT_R16G16_FLOAT, kReal, kReal, 1, kReal * 4}};
    volList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    volList->ResourceBarrier(1, &x);
    volList->Close();
    ID3D12CommandList* l[] = {volList.Get()};
    g.q->ExecuteCommandLists(1, l);
    g.wait();
    std::vector<float> out(kReal * kReal * 2);
    const uint16_t* h = nullptr;
    realBack->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint16_t**>(&h)));
    const auto half = [](uint16_t v) {
        const uint32_t s = (v >> 15) & 1, e = (v >> 10) & 31, m = v & 1023;
        const float f = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                               : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
        return s ? -f : f;
    };
    for (size_t i = 0; i < out.size(); ++i) out[i] = half(h[i]);
    realBack->Unmap(0, nullptr);
    return out;
}
// The expected vector (render px, to where it was) of the point drawn at pixel (x, y) on car i's rear face, frame f.
void expected(int i, int x, int y, int f, float& ex, float& ey) {
    const float nx = (x + 0.5f) / kReal * 2 - 1, ny = 1 - (y + 0.5f) / kReal * 2;
    const float zc = car_z(i, f) - 2.29f - camera_z(f);
    const float px = nx * zc, py = ny * zc;
    const float zb = car_z(i, f - 1) - 2.29f - camera_z(f - 1);  // (the same point a frame before, in view)
    ex = (px / zb - nx) * kReal / 2, ey = -(py / zb - ny) * kReal / 2;
}

void volumes(Gpu& g, int& f) {
    constexpr int kN = 1000;
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&volAl));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, volAl.Get(), nullptr, IID_PPV_ARGS(&volList));
    volList->Close();
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                0,
                                mv::kMvvRowsBufferBytes,
                                1,
                                1,
                                1,
                                DXGI_FORMAT_UNKNOWN,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                D3D12_RESOURCE_FLAG_NONE};
    g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                   IID_PPV_ARGS(&volRows));
    write_rows(g);
    distinctMeshes = true;
    frameEnd = volumes_frame_end;
    // Keys off: nothing armed, nothing made.
    for (int k = 0; k < 3; ++k) frame(g, f++, kN, 30);
    const mv::VolumesTestCounts off = mv::object_volumes_counts_for_tests();
    gate("volumes_keys_off", off.readBacks == 0 && fake.calls == 0 && !off.held && !mv::impl::vol_wanted(),
         "read-backs " + std::to_string(off.readBacks) + ", volume calls " + std::to_string(fake.calls) +
             ", buffers of ours " + (off.held ? "yes" : "none") + ", motion textures drawable " +
             (mv::impl::vol_wanted() ? "yes" : "no"));
    // The key on without the volumes' entry: nothing copied (no buffers made); control: with it, buffers made.
    mv::impl::mvvResolveSeen.store(true);         // (the MSAA route's resolve recorded: ACE's)
    mv::object_volumes_any_pass_for_tests(true);  // (these draws bind no eye room)
    mv::object_volumes_apply_for_tests(nullptr);
    mv::set_object_motion(true);
    for (int k = 0; k < 3; ++k) frame(g, f++, kN, 30);
    const mv::VolumesTestCounts noEntry = mv::object_volumes_counts_for_tests();
    mv::object_volumes_apply_for_tests(fake_apply);
    frame(g, f++, kN, 30);
    const bool heldWithEntry = mv::object_volumes_counts_for_tests().held;
    gate("volumes_no_entry", !noEntry.held && noEntry.readBacks == 0,
         std::string("no volumes' entry: buffers of ours ") + (noEntry.held ? "made" : "none") + ", read-backs " +
             std::to_string(noEntry.readBacks) + " (" + (noEntry.offWhy ? noEntry.offWhy : "") + ")");
    control("volumes_no_entry", heldWithEntry,
            std::string("with the entry: buffers made ") + (heldWithEntry ? "yes" : "no"));
    // A static scene: no volume handed (the camera's vectors as they are, bit for bit).
    for (int k = 0; k < 12; ++k) frame(g, f++, kN, 0);
    const mv::VolumesTestCounts still = mv::object_volumes_counts_for_tests();
    gate("volumes_static", still.readBacks >= 4 && fake.calls == 0,
         "static scene: read-backs " + std::to_string(still.readBacks) + ", proven " + (still.proven ? "yes" : "no") +
             " (" + (still.offWhy ? still.offWhy : "") + "), volume calls " + std::to_string(fake.calls));
    // 30 moving, one of them our own car's part (moving with the camera): proven, 30 volumes an eye (our own part one
    // like any), handed as the route hands them.
    ownSlot = 2;
    for (int k = 0; k < 12; ++k) frame(g, f++, kN, 30);
    const mv::VolumesTestCounts moving = mv::object_volumes_counts_for_tests();
    gate("volumes_moving", moving.proven && fake.calls > 0 && fake.count == 30 && fake.shapeOk,
         "proven " + std::string(moving.proven ? "yes" : "no") + " (" + (moving.offWhy ? moving.offWhy : "") +
             "), calls " + std::to_string(fake.calls) + ", volumes the last call " + std::to_string(fake.count) +
             " of 30 moving, handed right " + (fake.shapeOk ? "yes" : "no: " + fake.why));
    // More than 256 moving parts: 256 a call.
    for (int k = 0; k < 6; ++k) frame(g, f++, kN, 400);
    gate("volumes_most", fake.count == 256 && fake.most == 256,
         "400 moving: volumes the last call " + std::to_string(fake.count) + ", most " + std::to_string(fake.most));
    // A frame whose list was submitted twice: its draws left out that frame, its blocks retired before reuse;
    // control: the next frames' volumes again.
    for (int k = 0; k < 4; ++k) frame(g, f++, kN, 30);
    const uint32_t twiceFrom = fake.calls;
    const mv::VolumesTestCounts beforeTwice = mv::object_volumes_counts_for_tests();
    submitTwice = true;
    frame(g, f++, kN, 30);
    submitTwice = false;
    const uint32_t twiceCalls = fake.calls - twiceFrom;
    for (int k = 0; k < 3; ++k) frame(g, f++, kN, 30);
    const mv::VolumesTestCounts afterTwice = mv::object_volumes_counts_for_tests();
    gate("volumes_unproven_list",
         twiceCalls == 0 && afterTwice.unprovenLists > beforeTwice.unprovenLists &&
             afterTwice.retired == beforeTwice.retired,
         "a list submitted twice: volume calls that frame " + std::to_string(twiceCalls) + ", unproven lists " +
             std::to_string(afterTwice.unprovenLists - beforeTwice.unprovenLists) +
             ", blocks retired (none: it was submitted before their reuse) " +
             std::to_string(afterTwice.retired - beforeTwice.retired));
    control("volumes_unproven_list", fake.calls - twiceFrom >= 2 && fake.count > 0,
            "the frames after it: calls " + std::to_string(fake.calls - twiceFrom - twiceCalls) + ", volumes " +
                std::to_string(fake.count) + " (a frame whose lists are proven is handed)");
    // Control: prevWorld a frame late: off, no more calls.
    for (int k = 0; k < 6; ++k) frame(g, f++, kN, 30, 2);
    const uint32_t lateCalls = fake.calls;
    for (int k = 0; k < 4; ++k) frame(g, f++, kN, 30, 2);
    const mv::VolumesTestCounts late = mv::object_volumes_counts_for_tests();
    control("volumes_prev_world", !late.proven && fake.calls == lateCalls,
            std::string("prevWorld a frame late: proven ") + (late.proven ? "yes" : "no") + " (" +
                (late.offWhy ? late.offWhy : "") + "), calls since " + std::to_string(fake.calls - lateCalls));
    // Control: the current block isn't the inverse's inverse: off.
    for (int k = 0; k < 8; ++k) frame(g, f++, kN, 30);
    const uint32_t backCalls = fake.calls;
    volCurrentWrong = true;
    for (int k = 0; k < 6; ++k) frame(g, f++, kN, 30);
    const uint32_t wrongFrom = fake.calls;
    for (int k = 0; k < 4; ++k) frame(g, f++, kN, 30);
    control("volumes_current_block", backCalls > lateCalls && fake.calls == wrongFrom,
            "back on after prevWorld came right: calls " + std::to_string(backCalls - lateCalls) +
                "; the current block not the inverse's inverse: calls since " + std::to_string(fake.calls - wrongFrom));
    volCurrentWrong = false;
    // The space: worlds about the camera handed as the camera rows' world are refused; control: back to absolute
    // worlds, on again.
    for (int k = 0; k < 8; ++k) frame(g, f++, kN, 30);
    const uint32_t absCalls = fake.calls;
    relativeWorlds = true;
    for (int k = 0; k < 6; ++k) frame(g, f++, kN, 30);
    const uint32_t relFrom = fake.calls;
    for (int k = 0; k < 4; ++k) frame(g, f++, kN, 30);
    const mv::VolumesTestCounts rel = mv::object_volumes_counts_for_tests();
    relativeWorlds = false;
    control("volumes_space", !rel.proven && fake.calls == relFrom && absCalls > wrongFrom,
            std::string("camera-relative worlds: proven ") + (rel.proven ? "yes" : "no") + " (" +
                (rel.offWhy ? rel.offWhy : "") + "), calls since " + std::to_string(fake.calls - relFrom) +
                "; absolute worlds before: calls " + std::to_string(absCalls - wrongFrom));
    // The real apply(): two cars ahead, one at our speed, one gaining 22.5 m/s (at 45 frames a second); the car
    // pixels' vectors against their analytic motion. Control: the world's vectors (as handed, zero) at those pixels.
    {
        const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                               0,
                               kReal,
                               kReal,
                               1,
                               1,
                               DXGI_FORMAT_R16G16_FLOAT,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_PPV_ARGS(&realMotion));
        td.Format = DXGI_FORMAT_R32_FLOAT, td.Flags = D3D12_RESOURCE_FLAG_NONE;
        g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                       nullptr, IID_PPV_ARGS(&realDepth));
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     kReal * kReal * 4,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                       IID_PPV_ARGS(&realBack));
        g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&realFence));
        simqvfr::d3d12_volumes::shaders_wait(60000);
        mv::object_volumes_apply_for_tests(&simqvfr::d3d12_volumes::apply);
        realScene = true, realFrom = f;
        for (int k = 0; k < 14; ++k) frame(g, f++, kN, 30);
        const mv::VolumesTestCounts rc = mv::object_volumes_counts_for_tests();
        const std::vector<float> got = read_motion(g);
        const int fNow = f - 1;
        double worst = 0, worstWorld = 0;
        int pixels = 0;
        for (int y = 0; y < kReal; ++y)
            for (int x = 0; x < kReal; ++x) {
                int which = -1;
                for (int i = 0; i < 2; ++i) {
                    const float zc = car_z(i, fNow) - 2.29f - camera_z(fNow);
                    if (std::fabs(real_depth(x, y, fNow) - 0.1f / zc) < 1e-7f) which = i;
                }
                if (which < 0) continue;
                float ex, ey;
                expected(which, x, y, fNow, ex, ey);
                const float* v = &got[(y * kReal + x) * 2];
                worst = std::max(worst, static_cast<double>(std::hypot(v[0] - ex, v[1] - ey)));
                worstWorld = std::max(worstWorld, static_cast<double>(std::hypot(ex, ey)));
                ++pixels;
            }
        gate("volumes_real_apply", pixels > 50 && worst < 0.05 && rc.drawn > 0,
             "two cars ahead through apply() (" + std::to_string(rc.drawn) + " calls drawn, proven " +
                 (rc.proven ? "yes" : "no") + "): " + std::to_string(pixels) + " car pixels, worst error " +
                 std::to_string(worst) + " px (largest motion " + std::to_string(worstWorld) + " px)");
        control(
            "volumes_real_apply", worstWorld > 0.05,
            "the world's vectors as handed (zero) at those pixels: off by up to " + std::to_string(worstWorld) + " px");
        realScene = false;
        mv::object_volumes_apply_for_tests(fake_apply);
    }
    // The key off: our buffers let go at the frame's end; control: on again, made again.
    mv::set_object_motion(false);
    frame(g, f++, kN, 30);
    const mv::VolumesTestCounts gone = mv::object_volumes_counts_for_tests();
    mv::set_object_motion(true);
    frame(g, f++, kN, 30);
    const bool madeAgain = mv::object_volumes_counts_for_tests().held;
    gate("volumes_release", !gone.held && gone.released > 0,
         std::string("the key off: buffers of ours ") + (gone.held ? "kept" : "let go") + ", releases " +
             std::to_string(gone.released));
    control("volumes_release", madeAgain, std::string("on again: made again ") + (madeAgain ? "yes" : "no"));
    ownSlot = -1;
    // The identity in our rows buffer, after the slots.
    mv::set_object_motion(false);
    frameEnd = nullptr, distinctMeshes = false;
    mv::object_volumes_apply_for_tests(nullptr);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // (a crash keeps every line printed before it)
    logic();
    same_results();
    volume_rules();
    recorder();
    // (the process's end marked, as the layer's DllMain marks it in a game: unmarked, the service's constants buffer
    // let go by its global's destructor runs its sentinel into live eyes' buffer table, already destroyed)
    simqvfr::log_process_ending();
    return test_result();
}
