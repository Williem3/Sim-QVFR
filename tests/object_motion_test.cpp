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
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "engine/d3d12_multiview.h"
#include "engine/periphery_mip.h"
#include "engine/multiview/logic_object_motion.h"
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
bool relativeWorlds = false, submitTwice = false;

double frame(Gpu& g, int f, int n, int moving, int lateBy = 1) {
    const size_t base = static_cast<size_t>(f % 2) * 2048 * 256;
    camZ = camera_z(f);
    for (int i = 0; i < n; ++i) {
        Obj now = scene_obj(i, f, moving, 1.5f), before = scene_obj(i, f - lateBy, moving, 1.5f);
        if (i == ownSlot) now.x = before.x = 0, now.z = camera_z(f) + 0.5f, before.z = camera_z(f - lateBy) + 0.5f;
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

void volume_rules() {
    spin_and_budget();
    // A wheel's bounds: a cylinder about its narrow axis; a body's: a box. Control: a 10 m block is no wheel.
    const float wlo[3] = {-0.33f, -0.33f, -0.12f}, whi[3] = {0.33f, 0.33f, 0.12f};
    const float blo[3] = {-1.0f, -0.65f, -2.3f}, bhi[3] = {1.0f, 0.65f, 2.3f};
    const mv::ObjVolumeShape w = mv::obj_volume_shape(wlo, whi, true), body = mv::obj_volume_shape(blo, bhi);
    gate("volume_shape",
         w.shape == SQVFR_VOLUME_CYLINDER && w.axis[2] == 1 && w.extents[0] >= 0.33f &&
             std::fabs(w.extents[1] - 0.12f) < 1e-5f && body.shape == SQVFR_VOLUME_BOX &&
             std::fabs(body.extents[2] - 2.3f) < 1e-5f,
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
    std::vector<float> rows((mv::kMvvRowsBytes + 64) / 4, 0.0f);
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
void volumes_frame_end(Gpu& g) {
    const uint32_t now = static_cast<uint32_t>(mv::impl::frames.load() + 1);
    mv::impl::vol_frame(now, true);
    write_rows(g);  // (this frame's camera, as the resolve leaves it)
    volAl->Reset();
    volList->Reset(volAl.Get(), nullptr);
    for (int e = 0; e < 2; ++e) {
        mv::impl::VolCall c;
        c.list = volList.Get(), c.eye = e, c.now = now, c.motion = g.ib.Get(), c.depth = g.ib.Get(),
        c.rows = volRows.Get();
        c.rect[2] = c.rect[3] = 64;
        const uint32_t slotAt = (static_cast<uint32_t>(e) * 2 + (now & 1)) * mv::kMvvSlotBytes + 16;
        c.nowOffset = slotAt + 16 * 7, c.beforeOffset = slotAt + 16 * 11, c.identityOffset = mv::kMvvRowsBytes;
        mv::impl::vol_apply(c);
    }
    mv::impl::vol_after(volList.Get(), now, volRows.Get(), mv::kMvvRowsBytes, 3, 0, 0);
    volList->Close();
    ID3D12CommandList* l[] = {volList.Get()};
    g.q->ExecuteCommandLists(1, l);
    mv::impl::vol_submitted(g.q.Get(), now);
}

void volumes(Gpu& g, int& f) {
    constexpr int kN = 1000;
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&volAl));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, volAl.Get(), nullptr, IID_PPV_ARGS(&volList));
    volList->Close();
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                0,
                                mv::kMvvRowsBytes + 64,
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
    mv::impl::mvvResolveSeen.store(true);  // (the MSAA route's resolve recorded: ACE's)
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
             afterTwice.retired > beforeTwice.retired,
         "a list submitted twice: volume calls that frame " + std::to_string(twiceCalls) + ", unproven lists " +
             std::to_string(afterTwice.unprovenLists - beforeTwice.unprovenLists) + ", blocks retired " +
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
    volume_rules();
    recorder();
    // (the process's end marked, as the layer's DllMain marks it in a game: unmarked, the service's constants buffer
    // let go by its global's destructor runs its sentinel into live eyes' buffer table, already destroyed)
    simqvfr::log_process_ending();
    return test_result();
}
