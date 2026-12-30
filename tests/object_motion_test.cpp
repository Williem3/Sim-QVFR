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
#include "test_util.h"

namespace mv = simqvfr::mv12;
using Microsoft::WRL::ComPtr;

namespace {

// (TEMPORARY, the exit crash's controls: every heap of the process walked and validated at a step)
void heaps_checked(const char* step) {
    HANDLE heaps[64];
    const DWORD n = GetProcessHeaps(64, heaps);
    int bad = 0;
    for (DWORD i = 0; i < n && i < 64; ++i) bad += HeapValidate(heaps[i], 0, nullptr) ? 0 : 1;
    std::printf("object motion heaps at %s: %lu heap(s), %d NOT valid\n", step, static_cast<unsigned long>(n), bad);
}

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
    ComPtr<ID3D12Resource> up, ib;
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
    return true;
}

// Frame f: `n` objects' blocks written (the first `moving` driving), one draw each with its root-2 block, submitted,
// the layer's end of frame. Returns the CPU time of recording the draws (us).
double frame(Gpu& g, int f, int n, int moving, int lateBy = 1) {
    const size_t base = static_cast<size_t>(f % 2) * 2048 * 256;
    for (int i = 0; i < n; ++i) {
        const mv::ObjDraw d = draw_of(scene_obj(i, f, moving, 1.5f), scene_obj(i, f - lateBy, moving, 1.5f));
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
    for (int i = 0; i < n; ++i) {
        g.l->SetGraphicsRootConstantBufferView(2, va + base + static_cast<UINT64>(i) * 256);
        g.l->DrawIndexedInstanced(3, i == 0 ? 1 : 2, 0, 0, 0);  // (one tyre-like draw: its parameters logged)
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    g.l->Close();
    ID3D12CommandList* lists[] = {g.l.Get()};
    g.q->ExecuteCommandLists(1, lists);
    mv::object_motion_frame();
    g.wait();
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
    return us;
}

void recorder() {
    mv::Options o;
    o.eyeW = o.eyeH = 64;
    o.stages = mv::kStagePost;
    o.liveEyes = !GetEnvironmentVariableW(L"OBJ_TEST_NO_LIVE", nullptr, 0);  // (the game's buffers followed)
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
    heaps_checked("4 frames, the key off");
    if (GetEnvironmentVariableW(L"OBJ_TEST_NO_KEY", nullptr, 0)) return;  // (TEMPORARY: the exit crash without the key)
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
    mv::set_object_motion_log(false);
    heaps_checked("the pairs read, the key off again");
    const double perOff = off / 4 / kN, perArmed = armedFrames ? armed / armedFrames / kN : 0,
                 perOn = plainFrames ? on / plainFrames / kN : 0;
    std::printf(
        "object motion: per draw (this PC, WARP, the service's whole draw hook included): key off %.3f us, on between "
        "pairs %.3f us, on a sampled frame %.3f us (%d frames)\n",
        perOff, perOn, perArmed, armedFrames);
    gate("recorder_cost", perArmed > 0 && perArmed - perOff < 5.0,
         "a sampled frame's extra per draw " + std::to_string(perArmed - perOff) + " us (bounded by 5 us)");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // (a crash keeps every line printed before it)
    heaps_checked("start");
    logic();
    heaps_checked("after the rules");
    recorder();
    heaps_checked("the recorder's objects let go");
    return test_result();
}
