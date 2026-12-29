// [experiment] ace_multiview_live_patch_ahead: a live constant patch whose source is in an upload heap made in a list of
// ours before the game's list. The by-pixel compute pass of live_dispatch_gate, its rows patched, at 50%: the pixels
// the same with the key off and on, the CPU writing the source after the list is recorded; the list executed twice
// with new values between; two lists in one ExecuteCommandLists; the key turned on mid-recording (that list in place);
// a default-heap source (in place); a released upload buffer's range forgotten, a newer buffer's taking its place.
// Control: our list run after the game's; a range noted without a sentinel stays (as the map before it did).
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/dlss_root_logic.h"

namespace mv12test {

namespace {

constexpr char kAheadCompute[] = R"(
cbuffer Pass : register(b0) { float4 rcpSize; };
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    dst[id] = float4((id.x + 0.5) * rcpSize.x, (id.y + 0.5) * rcpSize.y, 0.0, 1.0);
})";

}  // namespace

void live_ahead_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &range};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    std::string err;
    const auto cs = dxil::compile_hlsl(kAheadCompute, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    if (root && !cs.empty()) r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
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
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> tex[2], cb[2];
    for (int i = 0; i < 2; ++i) {
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&tex[i]));
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&cb[i]));
    }
    ComPtr<ID3D12DescriptorHeap> heap, cpuHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap));
    // (the game's lists, apart from the one the readbacks use: a list executed twice keeps what it recorded)
    ComPtr<ID3D12CommandAllocator> alloc2, alloc3;
    ComPtr<ID3D12GraphicsCommandList> list2, list3;
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2));
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc3));
    if (alloc2)
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr, IID_PPV_ARGS(&list2));
    if (alloc3)
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc3.Get(), nullptr, IID_PPV_ARGS(&list3));
    if (list2) list2->Close();
    if (list3) list3->Close();
    const bool made = pso && tex[0] && tex[1] && cb[0] && cb[1] && heap && cpuHeap && list2 && list3;
    if (!made) {
        std::printf("d3d12 multiview gate live-ahead setup: made=0 -> CHECK\n");
        check(false, "live ahead: the gate's pipeline, textures, buffers and lists are made");
        mv::live_eyes_for_tests(false);
        return;
    }
    const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (UINT i = 0; i < 2; ++i) {
        r.device->CreateUnorderedAccessView(tex[i].Get(), nullptr, &uv,
                                            {heap->GetCPUDescriptorHandleForHeapStart().ptr + i * step});
        r.device->CreateUnorderedAccessView(tex[i].Get(), nullptr, &uv,
                                            {cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + i * step});
    }
    // The game's pass on list `i` (its texture and buffer): the sentinel cleared, the dispatch reading its rows.
    // (mid: run right after the list's reset, before its pass; src: the buffer the pass reads, cb[i] by default)
    auto record = [&](int i, ID3D12GraphicsCommandList* l, ID3D12CommandAllocator* a,
                      const std::function<void()>& mid = {}, ID3D12Resource* src = nullptr) {
        a->Reset();
        l->Reset(a, pso.Get());
        if (mid) mid();
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu{heap->GetGPUDescriptorHandleForHeapStart().ptr + i * step};
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu{cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + i * step};
        const float sentinel[4] = {-2, -2, -2, -2};
        l->ClearUnorderedAccessViewFloat(gpu, cpu, tex[i].Get(), sentinel, 0, nullptr);
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = tex[i].Get();
        l->ResourceBarrier(1, &ub);
        l->SetComputeRootSignature(root.Get());
        l->SetComputeRootConstantBufferView(0, (src ? src : cb[i].Get())->GetGPUVirtualAddress());
        l->SetComputeRootDescriptorTable(1, gpu);
        l->Dispatch(kAtlasW / 8, kEye / 8, 1);
        l->ResourceBarrier(1, &ub);
        l->Close();
    };
    // (the CPU writes the source after the list is recorded, before its submission: a scale of the pass's 1 / size)
    auto source = [&](int i, float scale) {
        float* m = nullptr;
        cb[i]->Map(0, nullptr, reinterpret_cast<void**>(&m));
        const float rcp[4] = {scale / kAtlasW, scale / kEye, 0, 0};
        std::memcpy(m, rcp, sizeof(rcp));
        cb[i]->Unmap(0, nullptr);
    };
    auto submit = [&](std::initializer_list<ID3D12CommandList*> ls) {
        std::vector<ID3D12CommandList*> v(ls);
        r.queue->ExecuteCommandLists(static_cast<UINT>(v.size()), v.data());
        r.wait();
    };
    const UINT w = kEye / 2, h = kEye / 2;  // (the region at 50%)
    auto wrong = [&](int i, float scale) {
        const std::vector<float> px = read_slice(r, tex[i].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        int n = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &px[(y * kAtlasW + x) * 4];
                if (x >= 2 * w || y >= h) {
                    n += c[0] == -2.0f ? 0 : 1;
                    continue;
                }
                n += std::fabs(c[0] - scale * (x + 0.5f) / (2.0f * w)) < 1e-5f &&
                             std::fabs(c[1] - scale * (y + 0.5f) / h) < 1e-5f
                         ? 0
                         : 1;
            }
        return n;
    };
    mv::LiveRule rule;
    rule.stage = mv::kLiveStageCs;
    rule.shader = mv::live_hash(cs.data(), cs.size());
    rule.rows = 1;
    std::vector<mv::LiveRule> rules;
    rule.components = 1, rule.op = mv::kLiveInvX;
    rules.push_back(rule);
    rule.components = 2, rule.op = mv::kLiveInvY;
    rules.push_back(rule);
    mv::set_live_constants(rules);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    mv::set_eye_region(0.5, 0.5);
    // (a list executed twice keeps its focus-texture set to its next reset: the core lets an unused set go at its
    // first submission, which a second execution would read released)
    mv::focus_textures_keep_list_sets(true);
    for (int i = 0; i < 4; ++i) mv::frame_from(g, 3.0, 0);
    // One way (the key off or on): a list (the source written after recording), the same list executed twice with
    // new values between, two lists in one submission. Their wrong pixels in all, and the patches gone ahead.
    struct Way {
        int wrong = 0, errs = 0;
        uint64_t ahead = 0, pre = 0, upload = 0;
    };
    auto way = [&](bool on) {
        Way out;
        mv::set_live_patch_ahead(on);
        uint64_t a0 = 0, i0 = 0, p0 = 0, u0 = 0, a1 = 0, i1 = 0, p1 = 0, u1 = 0;
        mv::live_ahead_counts(a0, i0, p0, u0);
        mv::frame_from(g, 3.0, 0);
        record(0, list2.Get(), alloc2.Get());
        source(0, 1.0f);
        submit({list2.Get()});
        out.wrong += wrong(0, 1.0f);
        source(0, 3.0f);  // (executed again, new values: our list made again for it)
        submit({list2.Get()});
        out.wrong += wrong(0, 3.0f);
        mv::frame_from(g, 3.0, 0);
        record(0, list2.Get(), alloc2.Get());
        record(1, list3.Get(), alloc3.Get());
        source(0, 1.0f), source(1, 2.0f);
        submit({list2.Get(), list3.Get()});
        out.wrong += wrong(0, 1.0f) + wrong(1, 2.0f);
        out.errs = errors(on ? "live ahead on" : "live ahead off");
        mv::live_ahead_counts(a1, i1, p1, u1);
        out.ahead = a1 - a0, out.pre = p1 - p0, out.upload = u1 - u0;
        return out;
    };
    const Way off = way(false), on = way(true);
    const bool same = off.wrong == 0 && on.wrong == 0 && off.ahead == 0 && on.ahead >= 3 && on.pre >= 4 &&
                      off.upload >= 3 && on.upload >= 3 && on.errs == 0 && off.errs == 0;
    std::printf(
        "d3d12 multiview gate live-ahead: 50%%, off: wrong=%d ahead=%llu; on: wrong=%d ahead=%llu, lists of ours=%llu; "
        "upload sources %llu / %llu, debug errors %d / %d -> %s\n",
        off.wrong, static_cast<unsigned long long>(off.ahead), on.wrong, static_cast<unsigned long long>(on.ahead),
        static_cast<unsigned long long>(on.pre), static_cast<unsigned long long>(off.upload),
        static_cast<unsigned long long>(on.upload), off.errs, on.errs, same ? "PASS" : "CHECK");
    check(same,
          "live ahead: the same pixels both ways (a source written after recording, a list run twice, two lists)");
    // The key turned on mid-recording: that list in place whole (the same pixels, nothing ahead).
    uint64_t a0 = 0, i0 = 0, p0 = 0, u0 = 0, a1 = 0, i1 = 0, p1 = 0, u1 = 0;
    mv::set_live_patch_ahead(false);
    mv::live_ahead_counts(a0, i0, p0, u0);
    mv::frame_from(g, 3.0, 0);
    record(0, list2.Get(), alloc2.Get(), [] { mv::set_live_patch_ahead(true); });
    source(0, 1.0f);
    submit({list2.Get()});
    const int midWrong = wrong(0, 1.0f);
    mv::live_ahead_counts(a1, i1, p1, u1);
    const bool midOk = midWrong == 0 && a1 == a0 && i1 > i0;
    std::printf("d3d12 multiview gate live-ahead key on mid-recording: wrong=%d, ahead=%llu, in place=%llu -> %s\n",
                midWrong, static_cast<unsigned long long>(a1 - a0), static_cast<unsigned long long>(i1 - i0),
                midOk ? "PASS" : "CHECK");
    check(midOk, "live ahead: a recording begun with the key off stays in place when it is turned on mid-way");
    // A default-heap source (filled before, read as constants): in place with the key on, the same pixels.
    const D3D12_HEAP_PROPERTIES defBuf{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> cbDef;
    r.device->CreateCommittedResource(&defBuf, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      IID_PPV_ARGS(&cbDef));
    int defWrong = -1;
    if (cbDef) {
        source(0, 2.0f);
        alloc3->Reset();
        list3->Reset(alloc3.Get(), nullptr);
        list3->CopyBufferRegion(cbDef.Get(), 0, cb[0].Get(), 0, 256);
        D3D12_RESOURCE_BARRIER tb{};
        tb.Transition = {cbDef.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
        list3->ResourceBarrier(1, &tb);
        list3->Close();
        submit({list3.Get()});
        mv::live_ahead_counts(a0, i0, p0, u0);
        mv::frame_from(g, 3.0, 0);
        record(0, list2.Get(), alloc2.Get(), {}, cbDef.Get());
        source(0, 7.0f);  // (the upload buffer changed after: the default copy's values still read)
        submit({list2.Get()});
        defWrong = wrong(0, 2.0f);
        mv::live_ahead_counts(a1, i1, p1, u1);
    }
    const bool defOk = defWrong == 0 && a1 == a0 && i1 > i0;
    std::printf("d3d12 multiview gate live-ahead default source: wrong=%d, ahead=%llu, in place=%llu -> %s\n", defWrong,
                static_cast<unsigned long long>(a1 - a0), static_cast<unsigned long long>(i1 - i0),
                defOk ? "PASS" : "CHECK");
    check(defOk, "live ahead: a default-heap source stays in place with the key on");
    // A game list recorded with the key on, reset and recorded again without a submission (our list of the first
    // recording let go): the second's pixels right; a list recorded and released unsubmitted, the frames past the
    // second's pruning, then a list recorded and run: right.
    mv::set_live_patch_ahead(true);
    mv::live_ahead_counts(a0, i0, p0, u0);
    mv::frame_from(g, 3.0, 0);
    record(0, list2.Get(), alloc2.Get());
    record(0, list2.Get(), alloc2.Get());
    source(0, 4.0f);
    submit({list2.Get()});
    const int againWrong = wrong(0, 4.0f);
    mv::live_ahead_counts(a1, i1, p1, u1);
    const bool againOk = againWrong == 0 && p1 - p0 == 1 && a1 - a0 == 2;
    std::printf(
        "d3d12 multiview gate live-ahead reset unsubmitted: wrong=%d, ahead=%llu (2 recordings), lists of ours "
        "run=%llu "
        "-> %s\n",
        againWrong, static_cast<unsigned long long>(a1 - a0), static_cast<unsigned long long>(p1 - p0),
        againOk ? "PASS" : "CHECK");
    check(againOk, "live ahead: a list reset without a submission: the next recording's list of ours runs alone");
    int goneWrong = -1;
    {
        ComPtr<ID3D12CommandAllocator> alloc4;
        ComPtr<ID3D12GraphicsCommandList> list4;
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc4));
        if (alloc4)
            r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc4.Get(), nullptr, IID_PPV_ARGS(&list4));
        if (list4) {
            list4->Close();
            record(1, list4.Get(), alloc4.Get());  // (recorded, never submitted)
            list4.Reset(), alloc4.Reset();
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
            while (std::chrono::steady_clock::now() < until) {  // (the once-a-second pruning)
                mv::frame_from(g, 3.0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            record(0, list2.Get(), alloc2.Get());
            source(0, 6.0f);
            submit({list2.Get()});
            goneWrong = wrong(0, 6.0f);
        }
    }
    std::printf("d3d12 multiview gate live-ahead released unsubmitted: a list after it wrong=%d -> %s\n", goneWrong,
                goneWrong == 0 ? "PASS" : "CHECK");
    check(goneWrong == 0, "live ahead: a list released unsubmitted: its list of ours let go, the next list right");
    mv::set_live_patch_ahead(false);
    errors("live ahead mid-recording and default source");
    // A released upload buffer's range forgotten (its sentinel); a newer default buffer at its address (injected: the
    // address a newer buffer may take) and one overlapping it: never read as upload.
    ComPtr<ID3D12Resource> gone;
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&gone));
    const uint64_t va = gone ? gone->GetGPUVirtualAddress() : 0;
    const int alive = va ? mv::live_ahead_heap_for_tests(va, 16) : -1;
    gone.Reset();
    const int freed = va ? mv::live_ahead_heap_for_tests(va, 16) : -1;
    mv::live_buffer_note_for_tests(va, 256, D3D12_HEAP_TYPE_DEFAULT);
    const int newer = mv::live_ahead_heap_for_tests(va, 16);
    mv::live_buffer_note_for_tests(va, 256, D3D12_HEAP_TYPE_UPLOAD);
    mv::live_buffer_note_for_tests(va + 128, 256, D3D12_HEAP_TYPE_DEFAULT);  // (newer, over the upload range's end)
    const int overlapped = mv::live_ahead_heap_for_tests(va, 16), past = mv::live_ahead_heap_for_tests(va + 200, 16);
    const bool forgetOk = alive == D3D12_HEAP_TYPE_UPLOAD && freed == 0 && newer == D3D12_HEAP_TYPE_DEFAULT &&
                          overlapped == 0 && past == D3D12_HEAP_TYPE_DEFAULT;
    std::printf(
        "d3d12 multiview gate live-ahead heaps: upload alive=%d, released=%d, a default one at its address=%d, an "
        "upload one overlapped by a newer default one=%d (the newer's=%d) -> %s\n",
        alive, freed, newer, overlapped, past, forgetOk ? "PASS" : "CHECK");
    check(forgetOk, "live ahead: a released buffer's heap forgotten, a newer one's taking its place");
    // Control: a range noted without a sentinel (as the map before kept every one): still upload after its "release".
    mv::live_buffer_note_for_tests(va, 256, D3D12_HEAP_TYPE_UPLOAD);
    const int kept = mv::live_ahead_heap_for_tests(va, 16);
    std::printf("d3d12 multiview gate live-ahead heaps control: a range never forgotten reads %d -> %s\n", kept,
                kept == D3D12_HEAP_TYPE_UPLOAD ? "FAIL as it must" : "CHECK");
    check(kept == D3D12_HEAP_TYPE_UPLOAD, "live ahead: the control: a range not forgotten still reads upload");
    mv::live_buffer_note_for_tests(va, 384, 0);  // (the tests' ranges: not known from here)
    const bool said = !log_last_here("live eyes: patches by source last second:").empty() ||
                      log_count("live eyes: patches by source last second:") > 0;
    // Control: our list after the game's: the game's pass reads our slot before it's written (a scale never seen).
    mv::set_live_patch_ahead(true);  // (the cases above left it off)
    mv::live_ahead_after_for_tests(true);
    mv::frame_from(g, 3.0, 0);
    record(0, list2.Get(), alloc2.Get());
    source(0, 5.0f);
    submit({list2.Get()});
    const int late = wrong(0, 5.0f);
    mv::live_ahead_after_for_tests(false);
    errors("live ahead control (expected)");
    std::printf("d3d12 multiview gate live-ahead control: our list after the game's, wrong=%d -> %s\n", late,
                late > 0 ? "FAIL as it must" : "CHECK");
    check(late > 0, "live ahead: the control: run after the game's list, the pass reads our slot unwritten");
    std::printf(
        "note live ahead: the per-second source line said in this run=%d (once a second: the gate may be shorter)\n",
        said ? 1 : 0);
    mv::set_live_patch_ahead(false);
    mv::focus_textures_keep_list_sets(false);
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
