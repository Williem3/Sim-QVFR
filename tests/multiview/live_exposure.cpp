// Live eyes' finer mip and the dispatch probes through the real hooks: a compute pass shaped as ACE's histogram (a
// load at thread id of mip `mip` (1.x), its bound test at `res` (0.zw), a uv of id x (1 / res) for the flags, 4x4
// threads over mip 2 of an atlas-size colour), given ACE's rules (games/ace/live_exposure.h, keyed to this shader).
// (recon: ace/four-views-live-exposure)
#include "multiview/live_exposure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

#include <mutex>

#include "engine/d3d12_multiview_probe.h"
#include "games/ace/live_exposure.h"

namespace mv12test {

// histogramAverage's shape: its pixelCount (0.x) as its dispatch reads it, out.
constexpr char kAverageCs[] = R"(
cbuffer A : register(b0) { uint pixelCount; float minLog; float logRange; float up; float4 r1; float4 r2; };
RWByteAddressBuffer outBuf : register(u0);
[numthreads(1, 1, 1)] void main() { outBuf.Store(0, pixelCount); })";
constexpr char kMeterCs[] = R"(
cbuffer H : register(b0) { float minLog; float oneOver; uint2 res; uint mip; uint useFlags; uint2 pad; };
Texture2D<float4> colorTex : register(t0);
RWByteAddressBuffer cov : register(u0);
RWByteAddressBuffer meta : register(u1);
RWTexture2D<float> lum : register(u2);
[numthreads(4, 4, 1)] void main(uint2 id : SV_DispatchThreadID) {
    if (id.x >= res.x || id.y >= res.y) return;
    const float u = (1.0 / float(res.x)) * float(id.x);
    const float v = (1.0 / float(res.y)) * float(id.y);
    const float4 c = colorTex.Load(int3(id, mip));
    uint was;
    cov.InterlockedAdd((id.y * 128 + id.x) * 4, 1, was);
    meta.InterlockedMax(16, mip + 1, was);
    meta.InterlockedMax(20, asuint(u), was);
    meta.InterlockedMax(24, asuint(v), was);
    if (id.x == 0 && id.y == 0) lum[uint2(0, 0)] = 0.75 + c.x * 0.0;
})";

// At 100%, 50% and 25% of a 64x64 eye: the texels read at the finer level cover the region there exactly once (none
// past it), the flags uv stays inside the region's share, the probe's shot gives the game's rows and the eyes' (mip -
// k, resolution and divisor x 2^k), the meta buffer as it was before the dispatch, the 1x1 output after it, and the
// game's own barriers after our reads meet the states they expect (no debug error). Controls: without the fix's rules
// at 25% the game's mip is read (4x the angle a texel); a probe on a texture register named as a buffer is refused.
void live_exposure_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 1}};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {2, ranges};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kMeterCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const uint64_t hash = mv::live_hash(cs.data(), cs.size());
    const auto avgCs = dxil::compile_hlsl(kAverageCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const uint64_t avgHash = mv::live_hash(avgCs.data(), avgCs.size());
    auto rules_of = [&](bool fix) {
        std::vector<mv::LiveRule> out;
        for (const ace::LiveConstRule& a : ace::live_rules(fix)) {
            if (a.shader != ace::kHistogramCs && a.shader != ace::kHistogramAverageCs) continue;
            mv::LiveRule m;
            m.stage = a.stage, m.shader = a.shader == ace::kHistogramCs ? hash : avgHash, m.reg = a.reg;
            m.rows = a.rows, m.row = a.row;
            m.components = a.components, m.op = static_cast<uint8_t>(a.op), m.type = static_cast<uint8_t>(a.type);
            m.srcRow = a.srcRow, m.srcComp = static_cast<uint8_t>(a.srcComp), m.coef = static_cast<uint8_t>(a.coef);
            out.push_back(m);
        }
        return out;
    };
    const std::vector<mv::LiveRule> fixRules = rules_of(true), offRules = rules_of(false);
    // (the post stage, as ACE's mod starts it: compute pipelines named by their CS and their threads recorded)
    mv::set_stages(mv::kStagePost, true);
    const int taken = mv::set_live_constants(fixRules);  // (before the pipeline: its bytecode is kept for the twin)
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rbh{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC cdsc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                   0,
                                   kAtlasW,
                                   kEye,
                                   1,
                                   0,
                                   DXGI_FORMAT_R8G8B8A8_UNORM,
                                   {1, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   D3D12_RESOURCE_FLAG_NONE};
    const D3D12_RESOURCE_DESC ldsc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                   0,
                                   1,
                                   1,
                                   1,
                                   1,
                                   DXGI_FORMAT_R32_FLOAT,
                                   {1, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    constexpr UINT kCov = kAtlasW * kEye * 4, kMeta = 256;
    auto buffer = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                      D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0,    bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  flags};
        ComPtr<ID3D12Resource> b;
        r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&b));
        return b;
    };
    ComPtr<ID3D12Resource> colour, lum;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cdsc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      nullptr, IID_PPV_ARGS(&colour));
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ldsc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&lum));
    ComPtr<ID3D12Resource> cov = buffer(def, kCov, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_STATE_COMMON),
                           meta = buffer(def, kMeta, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_COMMON),
                           cb = buffer(up, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ),
                           init = buffer(up, kCov + kMeta, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ),
                           back = buffer(rbh, kCov + kMeta, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    {
        void* m = nullptr;
        init->Map(0, nullptr, &m);
        std::memset(m, 0, kCov + kMeta);
        const uint32_t sentinel[4] = {0x11, 0x22, 0x33, 0x44};
        std::memcpy(static_cast<uint8_t*>(m) + kCov, sentinel, sizeof(sentinel));
        init->Unmap(0, nullptr);
        cb->Map(0, nullptr, &m);
        const uint32_t words[8] = {0, 0, kAtlasW >> 2, kEye >> 2, 2, 1, 0, 0};  // (mip 2: 32x16; pad 0 as a game's)
        std::memcpy(m, words, sizeof(words));
        cb->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> heap;
    // (a heap as large as a game's: the post stage gives it a tail of ours, where the probe's table goes)
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = UINT(-1);
    r.device->CreateShaderResourceView(colour.Get(), &sv, h);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_TYPELESS;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    uv.Buffer.NumElements = kCov / 4;
    h.ptr += step;
    r.device->CreateUnorderedAccessView(cov.Get(), nullptr, &uv, h);
    uv.Buffer.NumElements = kMeta / 4;
    h.ptr += step;
    r.device->CreateUnorderedAccessView(meta.Get(), nullptr, &uv, h);
    D3D12_UNORDERED_ACCESS_VIEW_DESC lv{};
    lv.Format = DXGI_FORMAT_R32_FLOAT;
    lv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    h.ptr += step;
    r.device->CreateUnorderedAccessView(lum.Get(), nullptr, &lv, h);
    // A second table (slots 4-7): the colour viewed from mip 2 (the grid's level), so the meter can't go finer: k 0.
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv2 = sv;
        sv2.Texture2D.MostDetailedMip = 2;
        h.ptr += step;
        r.device->CreateShaderResourceView(colour.Get(), &sv2, h);
        uv.Buffer.NumElements = kCov / 4;
        h.ptr += step;
        r.device->CreateUnorderedAccessView(cov.Get(), nullptr, &uv, h);
        uv.Buffer.NumElements = kMeta / 4;
        h.ptr += step;
        r.device->CreateUnorderedAccessView(meta.Get(), nullptr, &uv, h);
        h.ptr += step;
        r.device->CreateUnorderedAccessView(lum.Get(), nullptr, &lv, h);
    }
    // One dispatch as the game's: its buffers reset (copies), the pass, then the game's own barriers to copy them out
    // (their before states as the game left them: UNORDERED_ACCESS).
    std::vector<uint32_t> got(kCov / 4 + kMeta / 4);
    auto pass = [&]() {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {cov.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        b[1].Transition = {meta.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        r.list->ResourceBarrier(2, b);
        r.list->CopyBufferRegion(cov.Get(), 0, init.Get(), 0, kCov);
        r.list->CopyBufferRegion(meta.Get(), 0, init.Get(), kCov, kMeta);
        for (auto& x : b)
            x.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST,
            x.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        r.list->ResourceBarrier(2, b);
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        r.list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(8, 4, 1);
        for (auto& x : b)
            x.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            x.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        r.list->ResourceBarrier(2, b);
        r.list->CopyBufferRegion(back.Get(), 0, cov.Get(), 0, kCov);
        r.list->CopyBufferRegion(back.Get(), kCov, meta.Get(), 0, kMeta);
        D3D12_RESOURCE_BARRIER lb{};
        lb.Transition = {lum.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &lb);
        std::swap(lb.Transition.StateBefore, lb.Transition.StateAfter);
        r.list->ResourceBarrier(1, &lb);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        void* m = nullptr;
        back->Map(0, nullptr, &m);
        std::memcpy(got.data(), m, got.size() * 4);
        back->Unmap(0, nullptr);
    };
    // The texels read once inside the region at level `at` (2 x w by h at the launch's 1/2^at), none outside.
    auto wrong_at = [&](uint32_t w, uint32_t hgt, uint32_t at) {
        const uint32_t rw = (2 * w) >> at, rh = hgt >> at;
        int wrong = 0;
        for (uint32_t y = 0; y < kEye; ++y)
            for (uint32_t x = 0; x < kAtlasW; ++x) wrong += got[y * kAtlasW + x] != (x < rw && y < rh ? 1u : 0u);
        return wrong;
    };
    std::mutex shotsLock;
    std::vector<mv::DispatchProbe> probes(1);
    probes[0].shader = hash, probes[0].cbvRows = 2, probes[0].uavBefore = 1, probes[0].uavAfter[0] = 2;
    std::vector<mv::DispatchProbeShot> seen;
    mv::set_dispatch_probes(probes, [&](const std::vector<mv::DispatchProbeShot>& s) {
        std::lock_guard<std::mutex> lk(shotsLock);
        seen.insert(seen.end(), s.begin(), s.end());
    });
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    bool allOk = taken == static_cast<int>(fixRules.size());
    for (const double share : {1.0, 0.5, 0.25}) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        const uint32_t w = le.on() ? le.w : kEye, hh = le.on() ? le.h : kEye;
        const mv::LiveFactors f = mv::live_factors(kEye, kEye, w, hh);
        const uint32_t k = mv::live_finer_k(mv::live_finer_want(f.fx, f.fy), 2, 0, 7), at = 2 - k;
        mv::set_eye_region(share, share);
        mv::frame_from(g, 3.0, 0);
        pass();  // (the first frame of a share: the focus textures for the region come in use)
        for (int i = 0; i < 12; ++i) mv::frame_from(g, 3.0, 0);  // (a round its pass took handed over)
        Sleep(1100);                                             // (a probe round once a second)
        {
            std::lock_guard<std::mutex> lk(shotsLock);
            seen.clear();
        }
        mv::frame_from(g, 3.0, 0);  // (the round armed)
        pass();
        for (int i = 0; i < 12; ++i) mv::frame_from(g, 3.0, 0);  // (the shots handed over 10 frames on)
        const int wrong = wrong_at(w, hh, at);
        const uint32_t mipRead = got[kCov / 4 + 4] - 1;
        float uMax = 0;
        std::memcpy(&uMax, &got[kCov / 4 + 5], 4);
        const int errs = errors("live exposure");
        mv::DispatchProbeShot shot;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(shotsLock);
            if (!seen.empty()) shot = seen.back(), have = true;
        }
        float lumV = 0;
        std::memcpy(&lumV, &shot.after[0][0], 4);
        const uint32_t padX = le.on() ? (kAtlasW >> 2) << k : 0;
        const bool shotOk = have && shot.game[2] == kAtlasW >> 2 && shot.game[4] == 2 && shot.before[0] == 0x11 &&
                            lumV == 0.75f && shot.finer == k && shot.eyes[4] == at && shot.eyes[6] == padX &&
                            shot.got == (mv::kProbeGotRows | mv::kProbeGotBefore | mv::kProbeGotAfter0) &&
                            shot.groups[0] == 8 && shot.groups[1] == 4;
        const bool ok = wrong == 0 && mipRead == at && uMax < f.fx && errs == 0 && shotOk;
        allOk = allOk && ok;
        std::printf(
            "d3d12 multiview gate live-exposure %.0f%%: region %ux%u, k %u: read mip %u (wanted %u), texels wrong=%d, "
            "flags uv max %.4f of %.4f; probe shot=%d (rows game res %u mip %u, eyes mip %u divisor %u, before 0x%x, "
            "after %.2f, groups %ux%u, got %u), debug errors=%d -> %s\n",
            share * 100, w, hh, k, mipRead, at, wrong, uMax, f.fx, have ? 1 : 0, shot.game[2], shot.game[4],
            shot.eyes[4], shot.eyes[6], shot.before[0], lumV, shot.groups[0], shot.groups[1], shot.got, errs,
            ok ? "PASS" : "CHECK");
        check(ok, "live exposure: the finer mip covers the region once, the probe reads with no state left wrong");
    }
    // Both passes, as ACE's histogram then histogramAverage (its pixelCount 512, the launch's 32 x 16 texels), at the
    // 25% the loop left: on one list, and each on its own list of one ExecuteCommandLists; the average reads 512 (x
    // the share's area x 4^k, k 2) either way. Control: at a new region (50%) the average alone, before any metering
    // pass there: k 0, 512 x 0.25 = 128, named.
    D3D12_ROOT_PARAMETER ap[2] = {};
    ap[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    ap[0].Descriptor = {0, 0};
    ap[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ap[1].Descriptor = {0, 0};
    const std::vector<uint8_t> avgRootBlob = serialize({2, ap, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> avgRoot;
    r.device->CreateRootSignature(0, avgRootBlob.data(), avgRootBlob.size(), IID_PPV_ARGS(&avgRoot));
    D3D12_COMPUTE_PIPELINE_STATE_DESC ad{};
    ad.pRootSignature = avgRoot.Get();
    ad.CS = {avgCs.data(), avgCs.size()};
    ComPtr<ID3D12PipelineState> avgPso;
    r.device->CreateComputePipelineState(&ad, IID_PPV_ARGS(&avgPso));
    ComPtr<ID3D12Resource> avgCb = buffer(up, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ),
                           avgOut = buffer(def, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_STATE_COMMON),
                           avgBack = buffer(rbh, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    {
        void* m = nullptr;
        avgCb->Map(0, nullptr, &m);
        const uint32_t words[12] = {(kAtlasW >> 2) * (kEye >> 2), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        std::memcpy(m, words, sizeof(words));
        avgCb->Unmap(0, nullptr);
    }
    ComPtr<ID3D12CommandAllocator> alloc2;
    ComPtr<ID3D12GraphicsCommandList> list2;
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2));
    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr, IID_PPV_ARGS(&list2));
    list2->Close();
    bool coarseView = false;  // (the histogram's table: the second, its colour from mip 2)
    auto record_hist = [&](ID3D12GraphicsCommandList* l) {
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetPipelineState(pso.Get());
        l->SetComputeRootSignature(root.Get());
        l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        D3D12_GPU_DESCRIPTOR_HANDLE t = heap->GetGPUDescriptorHandleForHeapStart();
        if (coarseView) t.ptr += 4 * step;
        l->SetComputeRootDescriptorTable(1, t);
        l->Dispatch(8, 4, 1);
    };
    auto record_avg = [&](ID3D12GraphicsCommandList* l) {
        l->SetPipelineState(avgPso.Get());
        l->SetComputeRootSignature(avgRoot.Get());
        l->SetComputeRootConstantBufferView(0, avgCb->GetGPUVirtualAddress());
        l->SetComputeRootUnorderedAccessView(1, avgOut->GetGPUVirtualAddress());
        l->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {avgOut.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        l->ResourceBarrier(1, &b);
        l->CopyBufferRegion(avgBack.Get(), 0, avgOut.Get(), 0, 4);
    };
    // 0: both on one list; 1: the histogram on one list, the average on another; 2: the average alone.
    auto both = [&](int how) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        alloc2->Reset();
        list2->Reset(alloc2.Get(), nullptr);
        if (how != 2) record_hist(r.list.Get());
        if (how == 0) record_avg(r.list.Get());
        if (how != 0) record_avg(list2.Get());
        r.list->Close();
        list2->Close();
        ID3D12CommandList* lists[] = {r.list.Get(), list2.Get()};
        r.queue->ExecuteCommandLists(2, lists);
        r.wait();
        void* m = nullptr;
        uint32_t v = 0;
        avgBack->Map(0, nullptr, &m);
        std::memcpy(&v, m, 4);
        avgBack->Unmap(0, nullptr);
        return v;
    };
    mv::frame_from(g, 3.0, 0);
    const uint32_t oneList = both(0);
    mv::frame_from(g, 3.0, 0);
    const uint32_t twoLists = both(1);
    const int pairErrs = errors("live exposure pair");
    char otherNeedle[96];
    std::snprintf(otherNeedle, sizeof(otherNeedle), "finer mip: cs %016llx: its FINER ops on a list with no metering",
                  static_cast<unsigned long long>(avgHash));
    const bool otherSaid = !log_last_here(otherNeedle).empty();
    const bool pairOk = oneList == 512 && twoLists == 512 && otherSaid && pairErrs == 0;
    allOk = allOk && pairOk;
    std::printf(
        "d3d12 multiview gate live-exposure pair 25%%: pixelCount as the average read it: one list %u, two lists %u "
        "(512: the region's texels at k 2), the other list's k named=%d, debug errors=%d -> %s\n",
        oneList, twoLists, otherSaid ? 1 : 0, pairErrs, pairOk ? "PASS" : "CHECK");
    check(pairOk, "live exposure: histogram and histogramAverage agree on k on one list and on two");
    // The meter falls to k 0 at the same region (its view from mip 2 holds no finer level): the average on the other
    // list takes 0 with it, 512 x 0.0625 = 32, the count of the histogram's own 8 x 4 texels. Control: right before,
    // the average alone still reads the k 2 the meter last noted (512): without the meter's k 0 noted, the other list
    // would keep that one.
    mv::frame_from(g, 3.0, 0);
    const uint32_t stale = both(2);
    coarseView = true;
    mv::frame_from(g, 3.0, 0);
    const uint32_t zeroPair = both(1);
    coarseView = false;
    mv::frame_from(g, 3.0, 0);
    const uint32_t backTo = both(1);  // (k 2 noted again for the control below)
    const bool zeroOk = zeroPair == 32 && backTo == 512 && errors("live exposure k 0 pair") == 0;
    allOk = allOk && zeroOk;
    std::printf(
        "d3d12 multiview gate live-exposure pair k 0: the meter at k 0 on one list (a view from its level), the "
        "average on another: %u (32: the meter's own count); k 2 again after: %u -> %s\n",
        zeroPair, backTo, zeroOk ? "PASS" : "CHECK");
    check(zeroOk, "live exposure: the meter's k 0 reaches the other list's average");
    std::printf(
        "d3d12 multiview gate live-exposure pair k 0 control: the average alone before the meter's k 0, %u (the old "
        "k 2 kept) -> %s\n",
        stale, stale == 512 ? "FAIL as it must" : "CHECK");
    check(stale == 512, "live exposure: the control: until the meter is judged again the other list keeps its k");
    mv::set_eye_region(0.5, 0.5);
    mv::frame_from(g, 3.0, 0);
    both(2);  // (the first frame of a share)
    mv::frame_from(g, 3.0, 0);
    const uint32_t alone = both(2);
    char zeroNeedle[96];
    std::snprintf(zeroNeedle, sizeof(zeroNeedle), "finer mip: cs %016llx: its FINER ops at k 0",
                  static_cast<unsigned long long>(avgHash));
    const bool zeroSaid = !log_last_here(zeroNeedle).empty();
    std::printf(
        "d3d12 multiview gate live-exposure pair control: 50%%, the average alone before any metering there: %u "
        "(k 0), named=%d -> %s\n",
        alone, zeroSaid ? 1 : 0, alone == 128 && zeroSaid ? "FAIL as it must" : "CHECK");
    check(alone == 128 && zeroSaid, "live exposure: the control: with no metering pass at the region, k 0, named");
    mv::set_eye_region(0.25, 0.25);
    mv::frame_from(g, 3.0, 0);
    pass();
    const bool finerSaid = !log_last_here("live eyes: finer mip: cs").empty();
    std::printf("d3d12 multiview gate live-exposure line: the finer mip named=%d -> %s\n", finerSaid ? 1 : 0,
                finerSaid ? "PASS" : "CHECK");
    check(finerSaid, "live exposure: the finer mip's line");
    // Control: ACE's rules without the fix at 25%: the game's mip 2, 4x the angle a texel.
    mv::set_live_constants(offRules);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::frame_from(g, 3.0, 0);
    pass();
    const uint32_t offMip = got[kCov / 4 + 4] - 1;
    std::printf("d3d12 multiview gate live-exposure control: no fix at 25%%, mip read %u (the game's) -> %s\n", offMip,
                offMip == 2 ? "FAIL as it must" : "CHECK");
    check(offMip == 2, "live exposure: the control: without the fix the game's mip of the smaller picture");
    // Control: a probe naming the texture register as the buffer before: refused, named.
    probes[0].uavBefore = 2, probes[0].uavAfter[0] = mv::kProbeNone;
    mv::set_dispatch_probes(probes, [](const std::vector<mv::DispatchProbeShot>&) {});
    Sleep(1100);
    mv::frame_from(g, 3.0, 0);
    pass();
    const bool refusedSaid = !log_last_here("the buffer before not read: not a buffer view").empty();
    std::printf(
        "d3d12 multiview gate live-exposure probe control: a texture as the buffer before, refused named=%d "
        "-> %s\n",
        refusedSaid ? 1 : 0, refusedSaid ? "FAIL as it must" : "CHECK");
    check(refusedSaid, "dispatch probe: the control: a register that isn't a buffer view is refused");
    if (!allOk) {
        log_print("d3d12 multiview: live eyes", 0);
        log_print("d3d12 multiview: dispatch probe", 0);
    }
    errors("live exposure controls");
    mv::set_dispatch_probes({}, {});
    mv::set_stages(0, true);
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
