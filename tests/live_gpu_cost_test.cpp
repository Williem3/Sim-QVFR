// What the live eyes' constant patches cost a real graphics card (local only; WARP can't answer it):
//   SIM_QVFR_LIVE_GPU_COST=1 sim_qvfr_tests live_gpu_cost_test   (the first hardware adapter; nothing runs without it)
// One direct list of 4000 small draws, each reading its constants from a buffer as the game's eye draws do, timed
// whole by two timestamps (none between the draws), with our patch as live_copy records it (the buffer to the UAV
// state, our compute pipeline, a dispatch, back to the constant state, the game's pipeline again): none, 30 and 120
// spread through the draws, 120 all before them; and the spread 120 split in two: the dispatch and the pipeline
// switches with no barrier, the barriers alone. Every case in turn each round, many rounds, the median and the spread.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "test_util.h"

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace {

constexpr char kVs[] = R"(
cbuffer K : register(b0) { float4 c; float4 rows[15]; };
cbuffer P : register(b1) { float2 at; float size; uint loops; };
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 p = float2(id == 1 ? 1 : 0, id == 2 ? 1 : 0) * size + at + rows[3].xy * 0.0;
    return float4(p * 2 - 1, 0.5, 1);
})";
constexpr char kPs[] = R"(
cbuffer K : register(b0) { float4 c; float4 rows[15]; };
cbuffer P : register(b1) { float2 at; float size; uint loops; };
float4 main(float4 pos : SV_Position) : SV_Target {
    float4 a = c;
    for (uint i = 0; i < loops; ++i) a = frac(a * 1.37 + c * 0.11 + pos.x * 1e-4);  // (a draw's own weight)
    return a;
})";
// (our patch: the game's rows copied, two of them scaled, as the live constants are)
constexpr char kCs[] = R"(
cbuffer S : register(b0) { float4 src[16]; };
cbuffer F : register(b1) { float4 f; };
RWStructuredBuffer<float4> dst : register(u0);
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x < 16) dst[id.x] = id.x == 3 || id.x == 5 ? src[id.x] * f : src[id.x];
})";

ComPtr<ID3DBlob> compile(const char* src, const char* target) {
    ComPtr<ID3DBlob> code, err;
    if (FAILED(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &err)))
        return nullptr;
    return code;
}

enum Case { kNone, kSpread30, kSpread120, kTogether120, kNoBarriers120, kBarriersOnly120, kAhead120, kEmpty, kCases };
constexpr const char* kNames[kCases] = {"no patches",
                                        "30 patches spread",
                                        "120 patches spread",
                                        "120 patches all before the draws",
                                        "120 spread: dispatch and switches, no barrier",
                                        "120 spread: barriers alone",
                                        "120 in a list of ours before it (its own submission)",
                                        "no draws (the timer's own)"};
constexpr int kPatches[kCases] = {0, 30, 120, 120, 120, 120, 120, 0};

// One pass of every case: draws covering `size` of the target each, `loops` iterations a pixel (0: ACE's smallest
// draws; the weight is raised until the plain list takes `aimMs`, when given).
int cost(float size, uint32_t loops, double aimMs) {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 1;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                         IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
         ++i) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adapter.Reset();
    }
    ComPtr<ID3D12Device> device;
    if (!adapter || FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::printf("live gpu cost: no hardware adapter -> CHECK\n");
        return 1;
    }
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
    const ComPtr<ID3DBlob> vs = compile(kVs, "vs_5_0"), ps = compile(kPs, "ps_5_0"), cs = compile(kCs, "cs_5_0");
    if (!vs || !ps || !cs) {
        std::printf("live gpu cost: the shaders didn't compile -> CHECK\n");
        return 1;
    }
    auto root = [&](const D3D12_ROOT_PARAMETER* p, UINT n) {
        const D3D12_ROOT_SIGNATURE_DESC rd{n, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, err;
        ComPtr<ID3D12RootSignature> r;
        if (SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
            device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&r));
        return r;
    };
    D3D12_ROOT_PARAMETER gp[2] = {}, cp[3] = {};
    gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    gp[1].Constants = {1, 0, 4};
    cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cp[1].Constants = {1, 0, 4};
    cp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const ComPtr<ID3D12RootSignature> gfxRoot = root(gp, 2), csRoot = root(cp, 3);
    constexpr UINT kW = 2496, kH = 1344;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = gfxRoot.Get();
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> gfx, comp;
    if (gfxRoot) device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&gfx));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = csRoot.Get();
    cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (csRoot) device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&comp));
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD},
        back{D3D12_HEAP_TYPE_READBACK};
    auto buffer = [&](const D3D12_HEAP_PROPERTIES& h, UINT64 bytes, D3D12_RESOURCE_FLAGS f, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  f};
        ComPtr<ID3D12Resource> r;
        device->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    // (the game's constants; our ring of patched copies, 256 B a slot; a second ring kept in the UAV state, for the
    // case with no barrier: its copies aren't read by the draws)
    const ComPtr<ID3D12Resource> src = buffer(up, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ),
                                 ring = buffer(def, 256 * 128, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER),
                                 loose = buffer(def, 256 * 128, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                 out = buffer(back, 16, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kW,
                                 kH,
                                 1,
                                 1,
                                 DXGI_FORMAT_R8G8B8A8_UNORM,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> target;
    device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    IID_PPV_ARGS(&target));
    if (!gfx || !comp || !src || !ring || !loose || !out || !target) {
        std::printf("live gpu cost: a pipeline or a resource wasn't made -> CHECK\n");
        return 1;
    }
    {
        float* m = nullptr;
        src->Map(0, nullptr, reinterpret_cast<void**>(&m));
        for (int i = 0; i < 64; ++i) m[i] = 0.25f + 0.01f * i;
        src->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> rtvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    ComPtr<ID3D12QueryHeap> queries;
    const D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    device->CreateQueryHeap(&qd, IID_PPV_ARGS(&queries));
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue));
    UINT64 freq = 0;
    queue->GetTimestampFrequency(&freq);
    ComPtr<ID3D12CommandAllocator> alloc, preAlloc;
    ComPtr<ID3D12GraphicsCommandList> list, pre;
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
    list->Close();
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&preAlloc));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, preAlloc.Get(), nullptr, IID_PPV_ARGS(&pre));
    pre->Close();
    ComPtr<ID3D12Fence> fence;
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    UINT64 fenceValue = 0;
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    constexpr int kDraws = 4000, kRounds = 60, kWarm = 8;
    const D3D12_VIEWPORT v{0, 0, float(kW), float(kH), 0, 1};
    const D3D12_RECT sc{0, 0, LONG(kW), LONG(kH)};
    // One patch at slot `slot` (barriers, compute, back), as live_copy records it; the next draws read our copy.
    auto patch = [&](int slot, bool barriers, bool dispatch) {
        const D3D12_GPU_VIRTUAL_ADDRESS at =
            (dispatch && !barriers ? loose : ring)->GetGPUVirtualAddress() + 256ull * slot;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {ring.Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        if (barriers) list->ResourceBarrier(1, &b);
        if (dispatch) {
            const float f[4] = {0.5f, 0.75f, 2.0f, 1.0f};
            list->SetPipelineState(comp.Get());
            list->SetComputeRootSignature(csRoot.Get());
            list->SetComputeRootConstantBufferView(0, src->GetGPUVirtualAddress());
            list->SetComputeRoot32BitConstants(1, 4, f, 0);
            list->SetComputeRootUnorderedAccessView(2, at);
            list->Dispatch(1, 1, 1);
        }
        if (barriers) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }
        if (dispatch) list->SetPipelineState(gfx.Get());
        if (barriers) list->SetGraphicsRootConstantBufferView(0, ring->GetGPUVirtualAddress() + 256ull * slot);
    };
    bool ok = true;
    // One list of case `c` recorded, run and timed whole (ms; -1 when it failed).
    auto timed = [&](int c) {
        if (c == kAhead120) {  // (our list: every patch under one barrier pair, submitted on its own first)
            preAlloc->Reset();
            pre->Reset(preAlloc.Get(), comp.Get());
            pre->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {ring.Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            pre->ResourceBarrier(1, &b);
            pre->SetComputeRootSignature(csRoot.Get());
            const float f[4] = {0.5f, 0.75f, 2.0f, 1.0f};
            for (int p = 0; p < kPatches[c]; ++p) {
                pre->SetComputeRootConstantBufferView(0, src->GetGPUVirtualAddress());
                pre->SetComputeRoot32BitConstants(1, 4, f, 0);
                pre->SetComputeRootUnorderedAccessView(2, ring->GetGPUVirtualAddress() + 256ull * p);
                pre->Dispatch(1, 1, 1);
            }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            pre->ResourceBarrier(1, &b);
            if (FAILED(pre->Close())) return -1.0;
            ID3D12CommandList* ps[] = {pre.Get()};
            queue->ExecuteCommandLists(1, ps);
        }
        alloc->Reset();
        list->Reset(alloc.Get(), gfx.Get());
        list->SetGraphicsRootSignature(gfxRoot.Get());
        list->SetGraphicsRootConstantBufferView(0, src->GetGPUVirtualAddress());
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        list->RSSetViewports(1, &v);
        list->RSSetScissorRects(1, &sc);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (c != kAhead120) list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        const int n = kPatches[c];
        const bool barriers = c != kNoBarriers120, dispatch = c != kBarriersOnly120;
        if (c == kTogether120)
            for (int p = 0; p < n; ++p) patch(p, barriers, dispatch);
        const int draws = c == kEmpty ? 0 : kDraws;
        const int every = n ? draws / n : 0;
        int slot = 0;
        for (int d = 0; d < draws; ++d) {
            if (c != kTogether120 && n && d % every == every / 2 && slot < n) {
                if (c == kAhead120)  // (the draws read our copies, made before the list: nothing between them)
                    list->SetGraphicsRootConstantBufferView(0, ring->GetGPUVirtualAddress() + 256ull * slot++);
                else
                    patch(slot++, barriers, dispatch);
            }
            const float at[2] = {(d % 61) / 61.0f * (1 - size), (d / 61 % 61) / 61.0f * (1 - size)};
            uint32_t k4[4] = {};
            std::memcpy(k4, at, sizeof(at));
            std::memcpy(&k4[2], &size, 4);
            k4[3] = loops;
            list->SetGraphicsRoot32BitConstants(1, 4, k4, 0);
            list->DrawInstanced(3, 1, 0, 0);
        }
        list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, out.Get(), 0);
        if (FAILED(list->Close())) return -1.0;
        ID3D12CommandList* ls[] = {list.Get()};
        queue->ExecuteCommandLists(1, ls);
        queue->Signal(fence.Get(), ++fenceValue);
        fence->SetEventOnCompletion(fenceValue, done);
        WaitForSingleObject(done, INFINITE);
        UINT64* t = nullptr;
        const D3D12_RANGE all{0, 16};
        out->Map(0, &all, reinterpret_cast<void**>(&t));
        const double r = static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(freq);
        const D3D12_RANGE none{0, 0};
        out->Unmap(0, &none);
        return r;
    };
    if (aimMs > 0)  // (the draws' weight raised until the plain list takes about ACE's GPU time a frame)
        for (loops = std::max<uint32_t>(loops, 1); loops < 65536; loops *= 2)
            if (timed(kNone) >= aimMs) break;
    std::vector<double> ms[kCases];
    for (int round = 0; round < kRounds + kWarm; ++round)
        for (int k = 0; k < kCases; ++k) {
            const int c = (k + round) % kCases;  // (the order turned each round)
            const double t = timed(c);
            if (t < 0) ok = false;
            if (round >= kWarm && t >= 0) ms[c].push_back(t);
        }
    CloseHandle(done);
    if (FAILED(device->GetDeviceRemovedReason())) ok = false;
    double median[kCases] = {}, p10[kCases] = {}, p90[kCases] = {};
    for (int c = 0; c < kCases; ++c) {
        std::sort(ms[c].begin(), ms[c].end());
        if (ms[c].empty()) continue;
        median[c] = ms[c][ms[c].size() / 2];
        p10[c] = ms[c][ms[c].size() / 10];
        p90[c] = ms[c][ms[c].size() * 9 / 10];
    }
    std::printf(
        "live gpu cost: %s, %d draws a list (each %.0f%% of the target's side, %u iterations a pixel), %d rounds a "
        "case "
        "(after %d to warm up), the list timed whole\n",
        name, kDraws, size * 100, loops, kRounds, kWarm);
    for (int c = 0; c < kCases; ++c)
        std::printf(
            "live gpu cost gate %-48s: median %.4f ms (p10 %.4f, p90 %.4f), %+.4f ms against none, %+.5f ms a patch "
            "-> MEASURED\n",
            kNames[c], median[c], p10[c], p90[c], median[c] - median[kNone],
            kPatches[c] ? (median[c] - median[kNone]) / kPatches[c] : 0.0);
    const bool measured = ok && !ms[kNone].empty() && median[kNone] > 0;
    for (int c = 0; c < kCases; ++c) ok = ok && ms[c].size() == static_cast<size_t>(kRounds);
    std::printf("live gpu cost gate: every case timed %d times, the device kept=%d -> %s\n", kRounds,
                ok && measured ? 1 : 0, ok && measured ? "PASS" : "CHECK");
    check(ok && measured, "live gpu cost: every case timed on the hardware adapter");
    // Control: the list without its draws times far below the draws: the timer sees the draws' work.
    const bool timerSees = median[kEmpty] < 0.5 * median[kNone];
    std::printf("live gpu cost gate control: no draws %.4f ms against the draws' %.4f ms -> %s\n", median[kEmpty],
                median[kNone], timerSees ? "FAIL as it must" : "CHECK");
    check(timerSees, "live gpu cost: the control: the timer sees the draws");
    return 0;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!GetEnvironmentVariableA("SIM_QVFR_LIVE_GPU_COST", nullptr, 0)) {
        std::puts("note live gpu cost: a local run on the hardware adapter (SIM_QVFR_LIVE_GPU_COST=1); skipped");
        return test_result();
    }
    cost(0.03f, 0, 0);     // (small draws: any drain at its largest)
    cost(0.12f, 1, 10.0);  // (draws that take about ACE's GPU time a frame, 8 to 15 ms in all)
    return test_result();
}
