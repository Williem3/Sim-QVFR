// The live eyes gates for added rows, divisors and the queue.
#include "multiview/live_rows_queue.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// Live eyes' row adds through the real hooks: a compute pass that copies its constants (b0, 31 rows, a root CBV) out
// as its dispatch reads them, given ACE's GPU-particle rules (games/ace/live_constants.h, keyed to this shader): scales,
// adds of another row and of a component of the same row, with each coefficient kind. At 75% and 50% the GPU patch's
// copy bit-identical to the CPU reference (live_apply), the dispatch's one group kept. Control: the reference without
// the adds differs from what the GPU wrote.
constexpr char kLiveRows[] = R"(
cbuffer Pass : register(b0) { uint4 rows[31]; };
RWByteAddressBuffer dst : register(u0);
[numthreads(31, 1, 1)] void main(uint i : SV_DispatchThreadID) { dst.Store4(i * 16, rows[i]); })";
void live_rowadd_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[1].Descriptor = {0, 0};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kLiveRows, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    constexpr UINT kBytes = 31 * 16;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 512, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> cb, out, back;
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    r.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&back));
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&out));
    std::vector<float> game(31 * 4);
    for (size_t i = 0; i < game.size(); ++i) game[i] = 0.37f * static_cast<float>(i % 13) - 1.1f + 0.01f * i;
    auto pass = [&]() {
        void* mapped = nullptr;
        cb->Map(0, nullptr, &mapped);
        std::memcpy(mapped, game.data(), kBytes);
        cb->Unmap(0, nullptr);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        r.list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
        r.list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &b);
        r.list->CopyBufferRegion(back.Get(), 0, out.Get(), 0, kBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        std::vector<uint32_t> words(31 * 4);
        const D3D12_RANGE range{0, kBytes};
        back->Map(0, &range, &mapped);
        std::memcpy(words.data(), mapped, kBytes);
        back->Unmap(0, nullptr);
        return words;
    };
    const uint64_t hash = mv::live_hash(cs.data(), cs.size());
    std::vector<mv::LiveRule> rules, scalesOnly;
    for (const ace::LiveConstRule& a : ace::kLiveConstRules) {
        if (a.shader != 0x55a619037f34f765ull) continue;
        mv::LiveRule m;
        m.stage = a.stage, m.shader = hash, m.reg = a.reg, m.rows = a.rows, m.row = a.row, m.components = a.components;
        m.op = static_cast<uint8_t>(a.op), m.type = static_cast<uint8_t>(a.type), m.srcRow = a.srcRow;
        m.srcComp = static_cast<uint8_t>(a.srcComp), m.coef = static_cast<uint8_t>(a.coef);
        rules.push_back(m);
        if (m.op != mv::kLiveAddX && m.op != mv::kLiveAddY) scalesOnly.push_back(m);
    }
    auto reference = [&](const std::vector<mv::LiveRule>& rs, const mv::LiveFactors& f) {
        std::vector<mv::LiveOp> ops;
        for (const mv::LiveRule& m : rs)
            if (m.op != mv::kLiveWholeGroups)
                ops.push_back({m.row, m.components, m.op, m.type, m.srcRow, m.srcComp, m.coef});
        std::vector<uint32_t> w(31 * 4);
        std::memcpy(w.data(), game.data(), kBytes);
        mv::live_apply(ops, w.data(), 31 * 4, f);
        return w;
    };
    const int taken = mv::set_live_constants(rules);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    bool allOk = true;
    std::vector<uint32_t> lastGpu;
    mv::LiveFactors lastF;
    for (const double share : {0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        const mv::LiveFactors f = mv::live_factors(kEye, kEye, le.w, le.h);
        mv::set_eye_region(share, share);
        mv::frame_from(g, 3.0, 0);
        pass();  // (the first frame of a share: the focus textures for the region come in use)
        mv::frame_from(g, 3.0, 0);
        const std::vector<uint32_t> gpu = pass();
        const std::vector<uint32_t> cpu = reference(rules, f);
        int differ = 0;
        for (size_t i = 0; i < gpu.size(); ++i) differ += gpu[i] != cpu[i] ? 1 : 0;
        const int errs = errors("live row adds");
        const bool ok = taken == static_cast<int>(rules.size()) && differ == 0 && gpu != reference({}, f) && errs == 0;
        allOk = allOk && ok;
        lastGpu = gpu;
        lastF = f;
        std::printf(
            "d3d12 multiview gate live-rowadd %.0f%%: %d rule(s) (scales, adds of a row and of a component), GPU copy "
            "vs CPU reference words differing=%d of %zu, debug errors=%d -> %s\n",
            share * 100, taken, differ, gpu.size(), errs, ok ? "PASS" : "CHECK");
        check(ok, "live constants: the GPU patch's row adds bit-identical to the CPU reference");
    }
    const std::vector<uint32_t> noAdds = reference(scalesOnly, lastF);
    int differ = 0;
    for (size_t i = 0; i < lastGpu.size(); ++i) differ += lastGpu[i] != noAdds[i] ? 1 : 0;
    std::printf("d3d12 multiview gate live-rowadd control: the reference without the adds, words differing=%d -> %s\n",
                differ, differ > 0 ? "FAIL as it must" : "CHECK");
    check(differ > 0, "live constants: the control: the adds change what the eyes' dispatch reads");
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
    (void)allOk;
}

// Live eyes' divisor twin (DIVISOR, dxil kDivisorFromRow): a by-pixel compute pass shaped as ACE's histogram (its
// bound test at `res` 0.zw, a uv of id x (1 / res), the unused pad 1.zw) over a room-size texture. Rules: res scaled
// (the bound test), pad = res as the game wrote it (COPY), the divisor from pad (the twin). At 75% and 50% the region
// holds id / the launch res (the uv the launch size's flags need), outside untouched; at 100% the game's shader (pad 0
// would divide by 0). Control: without the DIVISOR rule the uv is id / the region's res.
constexpr char kLiveDivisor[] = R"(
cbuffer H : register(b0) { float2 a; uint2 res; uint mip; uint useFlags; uint2 pad; };
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    if (id.x >= res.x || id.y >= res.y) return;
    dst[id] = float4((1.0 / float(res.x)) * float(id.x), (1.0 / float(res.y)) * float(id.y), 0.0, 1.0);
})";
void live_divisor_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &range};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kLiveDivisor, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const uint64_t hash = mv::live_hash(cs.data(), cs.size());
    mv::LiveRule rule;
    rule.stage = mv::kLiveStageCs, rule.shader = hash, rule.rows = 2;
    std::vector<mv::LiveRule> rules;
    rule.row = 0, rule.components = 4, rule.op = mv::kLiveScaleX, rule.type = mv::kLiveUint;
    rules.push_back(rule);
    rule.components = 8, rule.op = mv::kLiveScaleY;
    rules.push_back(rule);
    rule.row = 1, rule.components = 12, rule.op = mv::kLiveCopy, rule.srcRow = 0;
    rules.push_back(rule);
    rule.row = 0, rule.components = 12, rule.op = mv::kLiveDivisor, rule.srcRow = 1;
    rules.push_back(rule);
    mv::set_live_constants(rules);  // (before the pipeline: its bytecode is kept for the twin)
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kAtlasW,
                                 kEye,
                                 1,
                                 1,
                                 DXGI_FORMAT_R32G32B32A32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> tex, cb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&tex));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    ComPtr<ID3D12DescriptorHeap> heap, cpuHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    r.device->CreateUnorderedAccessView(tex.Get(), nullptr, &uv, heap->GetCPUDescriptorHandleForHeapStart());
    r.device->CreateUnorderedAccessView(tex.Get(), nullptr, &uv, cpuHeap->GetCPUDescriptorHandleForHeapStart());
    auto pass = [&]() {
        uint32_t* mapped = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        const uint32_t words[8] = {0, 0, kAtlasW, kEye, 0, 1, 0, 0};  // (pad 0, as a game leaves it)
        std::memcpy(mapped, words, sizeof(words));
        cb->Unmap(0, nullptr);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        const float sentinel[4] = {-2, -2, -2, -2};
        r.list->ClearUnorderedAccessViewFloat(heap->GetGPUDescriptorHandleForHeapStart(),
                                              cpuHeap->GetCPUDescriptorHandleForHeapStart(), tex.Get(), sentinel, 0,
                                              nullptr);
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = tex.Get();
        r.list->ResourceBarrier(1, &ub);
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        r.list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
        r.list->ResourceBarrier(1, &ub);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // Inside the region (2w x h): id / (dx, dy); outside: the sentinel.
    auto wrong_at = [&](UINT w, UINT h, double dx, double dy) {
        const std::vector<float> px = read_slice(r, tex.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &px[(y * kAtlasW + x) * 4];
                if (x >= 2 * w || y >= h) {
                    wrong += c[0] == -2.0f ? 0 : 1;
                    continue;
                }
                wrong += close_to(c[0], x / dx, 1e-5) && close_to(c[1], y / dy, 1e-5) ? 0 : 1;
            }
        return wrong;
    };
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    for (const double share : {1.0, 0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        const UINT w = le.on() ? le.w : kEye, h = le.on() ? le.h : kEye;
        mv::set_eye_region(share, share);
        mv::frame_from(g, 3.0, 0);
        pass();
        const int wrong = wrong_at(w, h, kAtlasW, kEye);
        const int errs = errors("live divisor");
        const bool ok = wrong == 0 && errs == 0;
        std::printf(
            "d3d12 multiview gate live-divisor %.0f%%: region %ux%u, uv = id / the launch res wrong=%d (outside not "
            "run), debug errors=%d -> %s\n",
            share * 100, w, h, wrong, errs, ok ? "PASS" : "CHECK");
        check(ok, "live divisor: the eyes' twin divides by the launch res, its bound test the region's");
    }
    const bool made = !log_last_here("its eyes' twin made").empty();
    std::printf("d3d12 multiview gate live-divisor twin: made and named=%d -> %s\n", made ? 1 : 0,
                made ? "PASS" : "CHECK");
    check(made, "live divisor: the twin is made and logged");
    // Control: the same rules without DIVISOR (the game's shader): the uv runs over the region's res.
    rules.pop_back();
    mv::set_live_constants(rules);
    mv::frame_from(g, 3.0, 0);
    pass();
    const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, 0.5, 0.5);
    const int noTwin = wrong_at(le.w, le.h, kAtlasW, kEye);
    std::printf("d3d12 multiview gate live-divisor control: no DIVISOR rule at 50%%, wrong=%d -> %s\n", noTwin,
                noTwin > 0 ? "FAIL as it must" : "CHECK");
    check(noTwin > 0, "live divisor: the control: without the twin the uv is the region's");
    errors("live divisor control");
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    log_print("d3d12 multiview: live eyes: constants: pipeline", 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

// Live eyes on a compute queue, with root constants, and an indirect dispatch: the by-pixel pass of live_dispatch_gate
// with its 1 / size in root constants (b0, 4 values), recorded on a compute list and executed on a compute queue. At
// 75% and 50% the region what a game of that size writes, outside untouched. Then the same pass dispatched by
// ExecuteIndirect: its group count is the GPU's, so the launch size holds from the next frame on (named). Control:
// the rules cleared on the compute queue: the region wrong.
constexpr char kLiveComputeRc[] = R"(
cbuffer Pass : register(b0) { float4 rcpSize; };
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    dst[id] = float4((id.x + 0.5) * rcpSize.x, (id.y + 0.5) * rcpSize.y, 0.0, 1.0);
})";
void live_queue_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 4};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &range};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kLiveComputeRc, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kAtlasW,
                                 kEye,
                                 1,
                                 1,
                                 DXGI_FORMAT_R32G32B32A32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> tex, args;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&tex));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&args));
    {
        uint32_t* m = nullptr;
        args->Map(0, nullptr, reinterpret_cast<void**>(&m));
        m[0] = kAtlasW / 8, m[1] = kEye / 8, m[2] = 1;
        args->Unmap(0, nullptr);
    }
    D3D12_INDIRECT_ARGUMENT_DESC ia{};
    ia.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC sd{12, 1, &ia, 0};
    ComPtr<ID3D12CommandSignature> sig;
    r.device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&sig));
    ComPtr<ID3D12DescriptorHeap> heap, cpuHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    r.device->CreateUnorderedAccessView(tex.Get(), nullptr, &uv, heap->GetCPUDescriptorHandleForHeapStart());
    r.device->CreateUnorderedAccessView(tex.Get(), nullptr, &uv, cpuHeap->GetCPUDescriptorHandleForHeapStart());
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    r.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&alloc));
    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
    list->Close();
    r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    uint64_t fenceValue = 0;
    auto pass = [&](bool indirect) {
        alloc->Reset();
        list->Reset(alloc.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        const float sentinel[4] = {-2, -2, -2, -2};
        list->ClearUnorderedAccessViewFloat(heap->GetGPUDescriptorHandleForHeapStart(),
                                            cpuHeap->GetCPUDescriptorHandleForHeapStart(), tex.Get(), sentinel, 0,
                                            nullptr);
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = tex.Get();
        list->ResourceBarrier(1, &ub);
        list->SetComputeRootSignature(root.Get());
        const float rcp[4] = {1.0f / kAtlasW, 1.0f / kEye, 0, 0};
        list->SetComputeRoot32BitConstants(0, 4, rcp, 0);
        list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        if (indirect)
            list->ExecuteIndirect(sig.Get(), 1, args.Get(), 0, nullptr, 0);
        else
            list->Dispatch(kAtlasW / 8, kEye / 8, 1);
        list->ResourceBarrier(1, &ub);
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fenceValue);
        while (fence->GetCompletedValue() < fenceValue) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    auto wrong_at = [&](UINT w, UINT h) {
        const std::vector<float> px = read_slice(r, tex.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &px[(y * kAtlasW + x) * 4];
                if (x >= 2 * w || y >= h) {
                    wrong += c[0] == -2.0f ? 0 : 1;
                    continue;
                }
                wrong += close_to(c[0], (x + 0.5) / (2.0 * w), 1e-5) && close_to(c[1], (y + 0.5) / h, 1e-5) ? 0 : 1;
            }
        return wrong;
    };
    mv::LiveRule rule;
    rule.stage = mv::kLiveStageCs, rule.shader = mv::live_hash(cs.data(), cs.size()), rule.rows = 1;
    std::vector<mv::LiveRule> rules;
    rule.components = 1, rule.op = mv::kLiveInvX;
    rules.push_back(rule);
    rule.components = 2, rule.op = mv::kLiveInvY;
    rules.push_back(rule);
    mv::set_live_constants(rules);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    {   // Before live is asked (the key off, or on with the mod holding, as ACE today): no ExecuteIndirect's signature
        // looked up and no list latches a region. The first live request arms it (the control: the per-call work the
        // path did on every call before).
        mv::live_arm_for_tests(false);
        uint64_t l0 = 0, i0 = 0, l1 = 0, i1 = 0, l2 = 0, i2 = 0, l3 = 0, i3 = 0;
        mv::live_eyes_for_tests(false);
        mv::live_work_counts(l0, i0);
        mv::frame_from(g, 3.0, 0);
        pass(true);
        mv::live_work_counts(l1, i1);
        mv::live_eyes_for_tests(true);
        mv::set_eye_region(0.5, 0.5, true);  // (the mod holds: ACE until its passes are resized)
        for (int k = 0; k < 3; ++k) {
            mv::frame_from(g, 3.0, 0);
            pass(true);
            pass(false);
        }
        mv::live_work_counts(l2, i2);
        const bool idle = i1 == i0 && l1 == l0 && i2 == i1 && l2 == l1;
        std::printf(
            "d3d12 multiview gate live-armed: key off: indirect lookups=%llu; on, the mod holding: lookups=%llu "
            "latches=%llu -> %s\n",
            static_cast<unsigned long long>(i1 - i0), static_cast<unsigned long long>(i2 - i1),
            static_cast<unsigned long long>(l2 - l1), idle ? "PASS" : "CHECK");
        check(idle, "live eyes: no per-call work before the first live request the mod doesn't hold");
        mv::set_eye_region(0.75, 0.75);  // (arms)
        mv::frame_from(g, 3.0, 0);
        pass(true);
        mv::live_work_counts(l3, i3);
        const bool armed = i3 > i2 && l3 > l2 && !log_last_here("live eyes: armed by the first live request").empty();
        std::printf(
            "d3d12 multiview gate live-armed control: armed (the work every call did before): lookups=%llu "
            "latches=%llu -> %s\n",
            static_cast<unsigned long long>(i3 - i2), static_cast<unsigned long long>(l3 - l2),
            armed ? "FAIL as it must" : "CHECK");
        check(armed, "live eyes: the control: once armed the per-call work runs");
        mv::set_eye_region(1, 1);
        mv::frame_from(g, 3.0, 0);
        pass(false);
        errors("live armed");
    }
    for (const double share : {0.75, 0.5}) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        mv::set_eye_region(share, share);
        mv::frame_from(g, 3.0, 0);
        pass(false);
        mv::frame_from(g, 3.0, 0);
        pass(false);
        const int wrong = wrong_at(le.w, le.h);
        const int errs = errors("live compute queue");
        const bool ok = wrong == 0 && errs == 0;
        std::printf(
            "d3d12 multiview gate live-queue %.0f%%: a compute queue, 1 / size in root constants, region %ux%u "
            "wrong=%d, "
            "debug errors=%d -> %s\n",
            share * 100, le.w, le.h, wrong, errs, ok ? "PASS" : "CHECK");
        check(ok, "live eyes: a compute queue's dispatch with root constants patched and cut to the region");
    }
    mv::set_live_constants({});
    mv::frame_from(g, 3.0, 0);
    pass(false);
    const int noRules = wrong_at(kEye / 2, kEye / 2);
    std::printf("d3d12 multiview gate live-queue control: no rules on the compute queue at 50%%, wrong=%d -> %s\n",
                noRules, noRules > 0 ? "FAIL as it must" : "CHECK");
    check(noRules > 0, "live eyes: the control: without rules the compute queue's pass is the launch size's");
    // ExecuteIndirect of the same pass: held from the next frame on, named.
    mv::set_live_constants(rules);
    mv::set_eye_region(0.75, 0.75);
    mv::frame_from(g, 3.0, 0);
    pass(false);
    mv::frame_from(g, 3.0, 0);
    pass(true);
    mv::frame_from(g, 3.0, 0);
    pass(true);
    ID3D12Resource* img = nullptr;
    D3D12_RESOURCE_STATES ist{};
    mv::frame_from(g, 3.0, 0);
    mv::debug_image(img, ist);
    float fx = 0, fy = 0;
    const bool live = mv::drawn_eye_region(fx, fy);
    const bool named = !log_last_here("an indirect dispatch's group count is the GPU's").empty();
    const int heldWrong = wrong_at(kEye, kEye);
    std::printf(
        "d3d12 multiview gate live-queue indirect: named=%d, the composed region live=%d, the launch size's pass "
        "wrong=%d -> %s\n",
        named ? 1 : 0, live ? 1 : 0, heldWrong, named && !live && heldWrong == 0 ? "PASS" : "CHECK");
    check(named && !live && heldWrong == 0,
          "live eyes: an indirect dispatch of a pass with rules holds the launch size");
    errors("live compute queue indirect");
    // The same ExecuteIndirect under WHOLE_GROUPS (its groups as given anyway: the GPU's count is what the rule wants)
    // with its constants still patched: no hold, the region stays. The rung above is its control (rules that cut).
    {
        std::vector<mv::LiveRule> whole = rules;
        mv::LiveRule w = rules[0];
        w.op = mv::kLiveWholeGroups;
        w.row = 0, w.components = 0;
        whole.push_back(w);
        mv::set_live_constants(whole);
        const int held0 = log_print("an indirect dispatch's group count is the GPU's", 1 << 30);
        mv::set_eye_region(0.6, 0.6);  // (a new share: the hold above, not a still one, tried again)
        for (int i = 0; i < 4; ++i) {
            mv::frame_from(g, 3.0, 0);
            pass(i == 0 ? false : true);
        }
        mv::frame_from(g, 3.0, 0);
        const mv::LiveEyesState st = mv::live_eyes_state();
        const bool liveNow = st.hold == 0 && st.liveW && st.liveW < st.launchW;
        const int held1 = log_print("an indirect dispatch's group count is the GPU's", 1 << 30);
        const int errs = errors("live compute queue indirect whole");
        const bool ok = liveNow && held1 == held0 && errs == 0;
        std::printf(
            "d3d12 multiview gate live-queue indirect whole: WHOLE_GROUPS, 3 indirect dispatches: live=%d, new "
            "holds=%d, debug errors=%d -> %s\n",
            liveNow ? 1 : 0, held1 - held0, errs, ok ? "PASS" : "CHECK");
        check(ok, "live eyes: an indirect dispatch of a WHOLE_GROUPS pass keeps the region");
    }
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass(false);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
