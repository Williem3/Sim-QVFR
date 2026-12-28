// The ghost probe's depth and logic checks and the mask twin cache.
#include "multiview/ghost_mask_cache.h"
#include "multiview/logic_pure.h"

namespace mv12test {


// The ghost probe's depth copy on WARP: slice 0 of a 4-sample two-slice depth (cleared 0.25, slice 1 0.75) and of a
// single-sample one with stencil (R24G8: 0.5 / 1.0), its region read by our compute through the views and the state
// moves the probe makes (DEPTH_WRITE -> NON_PIXEL_SHADER_RESOURCE on subresource 0 only). Control: today's rule takes
// no copy of the multisampled depth.
void ghost_depth_checks() {
    namespace gh = simqvfr::mv12::ghost;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "ghost depth: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> code[2], errors, blob;
    for (int ms = 0; ms < 2; ++ms) {
        const D3D_SHADER_MACRO defs[] = {{"GHOST_MS", ms ? "1" : "0"}, {nullptr, nullptr}};
        if (FAILED(D3DCompile(gh::kDepthCs, sizeof(gh::kDepthCs) - 1, "g", defs, nullptr, "main", "cs_5_0", 0, 0,
                              &code[ms], &errors))) {
            std::printf("%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            check(false, "ghost depth: the shader compiles");
            return;
        }
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 4};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    ComPtr<ID3D12PipelineState> pso[2];
    for (int ms = 0; ms < 2; ++ms) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.CS = {code[ms]->GetBufferPointer(), code[ms]->GetBufferSize()};
        dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso[ms]));
    }
    if (!root || !pso[0] || !pso[1]) {
        check(false, "ghost depth: the pipelines");
        return;
    }
    constexpr UINT W = 32, H = 16, X0 = 8, Y0 = 4, RW = 16, RH = 8;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rbp{D3D12_HEAP_TYPE_READBACK};
    const auto tex = [&](DXGI_FORMAT f, UINT64 w, UINT h, UINT slices, UINT samples, D3D12_RESOURCE_FLAGS fl,
                         D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h,
                                    static_cast<UINT16>(slices),        1, f, {samples, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,       fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ComPtr<ID3D12Resource> depth[2] = {tex(DXGI_FORMAT_R24G8_TYPELESS, W, H, 2, 1,
                                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                                       tex(DXGI_FORMAT_R32_TYPELESS, W, H, 2, 4,
                                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
    ComPtr<ID3D12Resource> ours = tex(DXGI_FORMAT_R32_FLOAT, RW, RH, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 256 * RH * 2,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    dev->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&back));
    ComPtr<ID3D12DescriptorHeap> heap, dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        dd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    dev->CreateDescriptorHeap(&dd, IID_PPV_ARGS(&dsvs));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               dstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const auto dsvAt = [&](UINT k) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{dsvs->GetCPUDescriptorHandleForHeapStart().ptr + k * dstep};
    };
    for (UINT ms = 0; ms < 2; ++ms)
        for (UINT sl = 0; sl < 2; ++sl) {
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = ms ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D24_UNORM_S8_UINT;
            dv.ViewDimension = ms ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            if (ms)
                dv.Texture2DMSArray = {sl, 1};
            else
                dv.Texture2DArray = {0, sl, 1};
            dev->CreateDepthStencilView(depth[ms].Get(), &dv, dsvAt(ms * 2 + sl));
        }
    for (UINT ms = 0; ms < 2; ++ms) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        DXGI_FORMAT srv{};
        const char* why = nullptr;
        gh::depth_route(ms ? 4 : 1, ms ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS, srv, why);
        sv.Format = srv;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (ms) {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            sv.Texture2DMSArray = {0, 1};
        } else {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray = {0, 1, 0, 1, 0, 0.0f};
        }
        dev->CreateShaderResourceView(depth[ms].Get(), &sv,
                                      {heap->GetCPUDescriptorHandleForHeapStart().ptr + (ms * 2) * step});
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_FLOAT;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(ours.Get(), nullptr, &uv,
                                       {heap->GetCPUDescriptorHandleForHeapStart().ptr + (ms * 2 + 1) * step});
    }
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    const float values[2][2] = {{0.5f, 1.0f}, {0.25f, 0.75f}};
    for (UINT ms = 0; ms < 2; ++ms)
        for (UINT sl = 0; sl < 2; ++sl)
            l->ClearDepthStencilView(dsvAt(ms * 2 + sl), D3D12_CLEAR_FLAG_DEPTH, values[ms][sl], 0, 0, nullptr);
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(root.Get());
    const uint32_t k[4] = {X0, Y0, RW, RH};
    for (UINT ms = 0; ms < 2; ++ms) {
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {depth[ms].Get(), 0, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        b[1].Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        l->ResourceBarrier(2, b);
        l->SetPipelineState(pso[ms].Get());
        l->SetComputeRoot32BitConstants(0, 4, k, 0);
        l->SetComputeRootDescriptorTable(
            1, {heap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(ms * 2) * step});
        l->Dispatch((RW + 7) / 8, (RH + 7) / 8, 1);
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        l->ResourceBarrier(1, &b[1]);
        D3D12_TEXTURE_COPY_LOCATION into{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        into.PlacedFootprint = {static_cast<UINT64>(256) * RH * ms, {DXGI_FORMAT_R32_FLOAT, RW, RH, 1, 256}};
        l->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
        std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
        l->ResourceBarrier(1, &b[0]);
    }
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    const uint8_t* m = nullptr;
    int wrong[2] = {};
    if (SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&m))))) {
        for (UINT ms = 0; ms < 2; ++ms)
            for (UINT y = 0; y < RH; ++y)
                for (UINT x = 0; x < RW; ++x) {
                    float v;
                    std::memcpy(&v, m + 256 * RH * ms + 256 * y + 4 * x, 4);
                    wrong[ms] += std::fabs(v - values[ms][0]) > 1e-3f ? 1 : 0;
                }
        back->Unmap(0, nullptr);
    } else {
        wrong[0] = wrong[1] = -1;
    }
    const bool removed = FAILED(dev->GetDeviceRemovedReason());
    const bool ok = wrong[0] == 0 && wrong[1] == 0 && !removed;
    std::printf(
        "d3d12 multiview gate ghost depth WARP: slice 0 of a x4 R32 depth (0.25; slice 1 0.75) wrong %d of %u, of a "
        "x1 R24G8 depth (0.5; slice 1 1.0) wrong %d of %u, device_removed=%d -> %s\n",
        wrong[1], RW * RH, wrong[0], RW * RH, removed ? 1 : 0, ok ? "PASS" : "CHECK");
    const bool todayCopies = gh::depth_route_before(4, DXGI_FORMAT_R32_TYPELESS) != gh::kDepthRefused;
    std::printf("d3d12 multiview gate ghost depth WARP control: today's probe on the x4 depth copies %d -> %s\n",
                todayCopies ? 1 : 0, todayCopies ? "CHECK" : "FAIL as it must");
    check(ok, "ghost depth: our compute reads slice 0's sample 0 of a multisampled depth, and a depth with stencil");
}

// The spray ghost's probe and bisect, offline. The probe's counters: a reader that read last frame's flags (the
// producer's frame before) counts its car's old place as stale; control, a reader of this frame's flags counts none.
// The bisect: its phases in order, 20 s each, one switch changed in each against the keys.
void ghost_logic_checks() {
    namespace gh = simqvfr::mv12::ghost;
    constexpr uint32_t kW = 16, kH = 4;
    // The flags: a car 4 px wide at x 2 in the frame before, at x 6 this frame (the head turned).
    std::vector<uint8_t> made0(kW * kH, 0), made1(kW * kH, 0);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < 4; ++x) made0[y * kW + 2 + x] = 1, made1[y * kW + 6 + x] = 1;
    const std::vector<uint8_t> staleSeen = made0, freshSeen = made1;
    const gh::Compare bad =
        gh::compare({made0.data(), kW}, {made0.data(), kW}, {made1.data(), kW}, {staleSeen.data(), kW}, kW, kH, 1);
    const gh::Compare good =
        gh::compare({made0.data(), kW}, {made0.data(), kW}, {made1.data(), kW}, {freshSeen.data(), kW}, kW, kH, 1);
    // (the car moved 4 px: 4 columns where only the old car is, 4 where only the new: 8 columns differ, all of them as
    // the frame before had them; the reader unchanged while the truth changed: the same 8 columns)
    const bool probeOk = bad.texels == kW * kH && bad.differ == 8 * kH && bad.stale == 8 * kH && bad.frozen == 8 * kH;
    std::printf(
        "d3d12 multiview gate ghost probe counters: a reader of last frame's flags: differ=%llu stale=%llu "
        "frozen=%llu of %llu (want %u, %u, %u) -> %s\n",
        static_cast<unsigned long long>(bad.differ), static_cast<unsigned long long>(bad.stale),
        static_cast<unsigned long long>(bad.frozen), static_cast<unsigned long long>(bad.texels), 8 * kH, 8 * kH,
        8 * kH, probeOk ? "PASS" : "CHECK");
    const bool controlStale = good.stale > 0 || good.differ > 0;
    std::printf(
        "d3d12 multiview gate ghost probe counters control: a reader of this frame's flags: differ=%llu stale=%llu "
        "-> %s\n",
        static_cast<unsigned long long>(good.differ), static_cast<unsigned long long>(good.stale),
        !controlStale ? "FAIL as it must" : "CHECK (a fresh reader counted stale)");
    check(probeOk && !controlStale, "ghost probe: last frame's flags at the reader counted stale, this frame's not");
    // Rows apart by their pitch (readback rows are 256-byte aligned): the same counts.
    std::vector<uint8_t> wide0(kH * 256, 0), wide1(kH * 256, 0), wideSeen(kH * 256, 0);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
            wide0[y * 256 + x] = made0[y * kW + x], wide1[y * 256 + x] = made1[y * kW + x],
                            wideSeen[y * 256 + x] = staleSeen[y * kW + x];
    const gh::Compare pitched =
        gh::compare({wide0.data(), 256}, {wide0.data(), 256}, {wide1.data(), 256}, {wideSeen.data(), 256}, kW, kH, 1);
    check(pitched.stale == bad.stale && pitched.differ == bad.differ, "ghost probe: rows read at their pitch");
    // The bisect.
    int order[gh::kPhases + 1];
    for (int i = 0; i <= gh::kPhases; ++i) order[i] = gh::phase_at(static_cast<uint64_t>(i) * 20000 + 19999, 20000);
    bool orderOk = order[gh::kPhases] == gh::kAllOn;
    for (int i = 0; i < gh::kPhases; ++i) orderOk = orderOk && order[i] == i;
    const gh::Switches keys;  // (the defaults: as configured with the keys at their defaults)
    int changed[gh::kPhases] = {};
    for (int p = 0; p < gh::kPhases; ++p) {
        const gh::Switches e = gh::effective(p, keys);
        changed[p] = (e.widen != keys.widen) + (e.wholeClear != keys.wholeClear) +
                     (e.twoViewports != keys.twoViewports) + (e.fadeSubst != keys.fadeSubst) +
                     (e.perEye != keys.perEye) + (e.composite != keys.composite) + (e.focusViews != keys.focusViews) +
                     (e.slice1 != keys.slice1) + (e.focusAa != keys.focusAa);
    }
    bool oneEach = changed[gh::kAllOn] == 0;
    for (int p = 1; p < gh::kPhases; ++p) oneEach = oneEach && changed[p] == 1;
    const gh::Switches none = gh::effective(-1, keys);
    const bool noneSame = none.widen && !none.wholeClear && !none.twoViewports && none.fadeSubst && none.perEye &&
                          none.composite && none.focusViews && none.slice1 && none.focusAa;
    const bool bisectOk =
        orderOk && oneEach && noneSame && gh::kPhases == 10 && !gh::effective(gh::kNoWiden, keys).widen &&
        gh::effective(gh::kWholeClear, keys).wholeClear && gh::effective(gh::kTwoViewports, keys).twoViewports &&
        !gh::effective(gh::kNoFadeSubst, keys).fadeSubst && !gh::effective(gh::kNoPerEye, keys).perEye &&
        !gh::effective(gh::kNoComposite, keys).composite && !gh::effective(gh::kNoFocusViews, keys).focusViews &&
        !gh::effective(gh::kNoSlice1, keys).slice1 && !gh::effective(gh::kNoFocusAa, keys).focusAa;
    std::string orderText;
    for (int i = 0; i <= gh::kPhases; ++i) orderText += (i ? " " : "") + std::to_string(order[i]);
    std::printf(
        "d3d12 multiview gate ghost bisect: %d phases at 20 s each, then round: %s; one switch changed in each (P0 "
        "none) %d; no bisect: the keys %d -> %s\n",
        gh::kPhases, orderText.c_str(), oneEach, noneSame, bisectOk ? "PASS" : "CHECK");
    const int noClock = gh::phase_at(140000, 0);
    std::printf("d3d12 multiview gate ghost bisect control: no phase length, phase %d at 140 s (stays P0) -> %s\n",
                noClock, noClock == gh::kAllOn ? "FAIL as it must" : "CHECK");
    check(bisectOk && noClock == gh::kAllOn, "ghost bisect: phases in order, one switch each, none without it");
    // The new phases latched by each list at its reset: focus views off as the GPU profile's P2 (the eyes alone, the
    // rooms still made), focus AA off as its P1; a profile phase of its own wins; slice 1 off is a flag of its own.
    // Control: today's latching (the profile's phase only) leaves a list in P0 in the focus-views-off phase.
    namespace pf = simqvfr::mv12::prof;
    const bool latchOk =
        gh::list_phase(gh::kNoFocusViews, pf::kP0) == pf::kP2 && gh::list_phase(gh::kNoFocusAa, pf::kP0) == pf::kP1 &&
        gh::list_phase(gh::kNoSlice1, pf::kP0) == pf::kP0 && gh::list_phase(gh::kNoFocusViews, pf::kP3) == pf::kP3 &&
        gh::list_phase(-1, pf::kP0) == pf::kP0;
    std::printf(
        "d3d12 multiview gate ghost bisect latch: focus views off -> P%d, focus AA off -> P%d, slice 1 off -> P%d, "
        "under the profile's P3 -> P%d, no bisect -> P%d -> %s\n",
        gh::list_phase(gh::kNoFocusViews, pf::kP0), gh::list_phase(gh::kNoFocusAa, pf::kP0),
        gh::list_phase(gh::kNoSlice1, pf::kP0), gh::list_phase(gh::kNoFocusViews, pf::kP3), gh::list_phase(-1, pf::kP0),
        latchOk ? "PASS" : "CHECK");
    const uint8_t latchedToday = pf::kP0;  // (today: a list latches prof::phase() alone)
    std::printf(
        "d3d12 multiview gate ghost bisect latch control: today's latching in the focus-views-off phase -> P%d -> %s\n",
        latchedToday, latchedToday == pf::kP2 ? "CHECK" : "FAIL as it must");
    check(latchOk, "ghost bisect: focus views off and focus AA off latch the GPU profile's P2 and P1 per list");

    // Frame-correct pairing. ACE records frame f's flags on one list and its reader on the other, a frame of ours
    // later (f1d34: two lists alternating), so our frame counter pairs frame f's reader with frame f + 1's producer.
    // The reader here reads its own frame's flags (no ghost): tagged by ACE's frame, no pixel counts as last frame's;
    // control, today's pairing by our frame counter counts the car's old place (the probe's own artifact).
    {
        constexpr uint32_t kPw = 24, kPh = 4, kFrames = 4;
        std::vector<uint8_t> made[kFrames + 1];
        for (uint32_t f = 1; f <= kFrames; ++f) {
            made[f].assign(kPw * kPh, 0);
            for (uint32_t y = 0; y < kH; ++y)
                for (uint32_t x = 0; x < 4; ++x) made[f][y * kW + 2 + 4 * f + x] = 1;  // (the car 4 px further a frame)
        }
        gh::Tagged truth[kFrames], seen[kFrames];
        for (uint32_t f = 1; f <= kFrames; ++f) {
            truth[f - 1] = {gh::shot_frame(f - 1, 1), f * 10ull, f};      // (its list's first marker clear: frame f)
            seen[f - 1] = {gh::shot_frame(f, 0), f * 10ull + 15, f + 1};  // (the next list, before its own clear)
        }
        const auto run = [&](const gh::Pairing& p) {
            uint64_t m = 0;
            for (const gh::Quad& q : p.quads) {
                const auto img = [&](const gh::Tagged* t, int i) {
                    // (each shot's image: the flags of the ACE frame it holds; a seen one reads its frame's flags)
                    const uint64_t f = t == truth ? t[i].frame : seen[i].frame;
                    return gh::Image{made[f].data(), kPw};
                };
                m += gh::compare(img(truth, q.truth0), img(seen, q.seen0), img(truth, q.truth1), img(seen, q.seen1), kW,
                                 kH, 1)
                         .stale;
            }
            return m;
        };
        const gh::Pairing byFrame = gh::pair_by_frame(truth, kFrames, seen, kFrames);
        const gh::Pairing byOurs = gh::pair_by_our_frame(truth, kFrames, seen, kFrames);
        const uint64_t mFrame = run(byFrame), mOurs = run(byOurs);
        const uint32_t cross = gh::cross_frame_pairs(byOurs, truth, seen);
        const bool ok = byFrame.quads.size() == 3 && byFrame.noBefore == 1 && byFrame.unresolved == 0 && mFrame == 0 &&
                        gh::shot_frame(7, 2) == 9;
        std::printf(
            "d3d12 multiview gate ghost pairing: by ACE's frame (GPU order) %zu pair(s), dropped %u (without the frame "
            "before %u), M=%llu -> %s\n",
            byFrame.quads.size(), byFrame.dropped(), byFrame.noBefore, static_cast<unsigned long long>(mFrame),
            ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate ghost pairing control: today's pairing by our frame counter, %zu pair(s), %u of them "
            "across ACE frames, M=%llu -> %s\n",
            byOurs.quads.size(), cross, static_cast<unsigned long long>(mOurs),
            mOurs > 0 && cross > 0 ? "FAIL as it must" : "CHECK (no artifact: the gate can't tell)");
        check(ok, "ghost pairing: a reader of its own frame's flags pairs with that frame's producer, nothing stale");
        check(mOurs > 0 && cross > 0, "ghost pairing control: our frame counter pairs different ACE frames");
        // A reader whose list was never submitted is dropped as unresolved, never paired.
        gh::Tagged lost[1] = {{0, 99, 9}};
        const gh::Pairing unresolved = gh::pair_by_frame(truth, kFrames, lost, 1);
        check(unresolved.unresolved == 1 && unresolved.quads.empty(), "ghost pairing: an unsubmitted reader dropped");
    }

    // The scene depth in every AA mode: under MSAA its sample 0 by our compute; control, today's rule (no copy of a
    // multisampled depth: f1d34's "the scene depth is multisampled (MSAA): no copy of it").
    {
        DXGI_FORMAT srv[6] = {};
        const char* why[6] = {};
        const gh::DepthRoute ms = gh::depth_route(4, DXGI_FORMAT_R32_TYPELESS, srv[0], why[0]);
        const gh::DepthRoute single = gh::depth_route(1, DXGI_FORMAT_R32_TYPELESS, srv[1], why[1]);
        const gh::DepthRoute typed = gh::depth_route(1, DXGI_FORMAT_D32_FLOAT, srv[2], why[2]);
        const gh::DepthRoute typedMs = gh::depth_route(4, DXGI_FORMAT_D32_FLOAT, srv[3], why[3]);
        const gh::DepthRoute stencil = gh::depth_route(1, DXGI_FORMAT_R24G8_TYPELESS, srv[4], why[4]);
        const gh::DepthRoute stencilMs = gh::depth_route(8, DXGI_FORMAT_R32G8X24_TYPELESS, srv[5], why[5]);
        const bool ok = ms == gh::kDepthSample0 && srv[0] == DXGI_FORMAT_R32_FLOAT && single == gh::kDepthCopy &&
                        typed == gh::kDepthCopy && typedMs == gh::kDepthRefused && why[3] &&
                        stencil == gh::kDepthSample0 && srv[4] == DXGI_FORMAT_R24_UNORM_X8_TYPELESS &&
                        stencilMs == gh::kDepthSample0 && srv[5] == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        std::printf(
            "d3d12 multiview gate ghost scene depth: x4 R32 %d (srv %d), x1 R32 %d, x1 D32 %d, x4 D32 %d (\"%s\"), x1 "
            "R24G8 %d, x8 R32G8X24 %d (0 copy, 1 sample 0, 2 refused) -> %s\n",
            ms, srv[0], single, typed, typedMs, why[3] ? why[3] : "-", stencil, stencilMs, ok ? "PASS" : "CHECK");
        const gh::DepthRoute before = gh::depth_route_before(4, DXGI_FORMAT_R32_TYPELESS);
        std::printf("d3d12 multiview gate ghost scene depth control: today's rule on the x4 depth -> %d -> %s\n",
                    before, before == gh::kDepthRefused ? "FAIL as it must" : "CHECK");
        check(ok && before == gh::kDepthRefused, "ghost scene depth: a multisampled depth's sample 0 compared too");
    }

    // The velocity check: rows that make a camera motion of 0.1 NDC in x (factor 0.5, -0.5: 0.05 a texel, 1.6 eye px
    // at 32 px wide) over a 16 x 8 region at 8,4 of a 32 x 16 eye; ACE's velocity matches it but for a car of 4 x 4
    // carrying last frame's motion (0.0625 more: 2 eye px off) and 2 x 2 texels ACE left zero. Control: today's probe
    // checks no velocity (nothing counted).
    {
        constexpr uint32_t kVw = 16, kVh = 8, kEyeW = 32, kEyeH = 16;
        gh::MotionRows m;
        for (int i = 0; i < 4; ++i) m.inv[i][i] = m.cur[i][i] = m.prev[i][i] = 1;
        m.prev[3][0] = -0.1f;  // (the previous frame's x 0.1 NDC to the left)
        m.factor[0] = 0.5f, m.factor[1] = -0.5f;
        std::vector<float> depth(kVw * kVh, 0.5f), vel(kVw * kVh * 2, 0.0f);
        for (uint32_t y = 0; y < kVh; ++y)
            for (uint32_t x = 0; x < kVw; ++x) {
                float* v = &vel[(y * kVw + x) * 2];
                v[0] = 0.05f;
                if (x >= 4 && x < 8 && y >= 2 && y < 6) v[0] += 0.0625f;  // (the car)
                if (x >= 12 && x < 14 && y < 2) v[0] = 0;                 // (ACE's zero texels)
            }
        float at[2] = {};
        const bool rebuilt = gh::camera_motion_at(m, 0.5f, 0.5f, 0.5f, at) && std::fabs(at[0] - 0.05f) < 1e-5f &&
                             std::fabs(at[1]) < 1e-5f;
        const gh::Velocity v =
            gh::velocity_check(m, depth.data(), kVw, vel.data(), kVw * 2, 8, 4, kVw, kVh, kEyeW, kEyeH, 1.0f);
        const double meanX = v.disagree ? v.dx / v.disagree : 0;
        const bool ok = rebuilt && v.texels == kVw * kVh && v.zero == 4 && v.compared == kVw * kVh - 4 &&
                        v.disagree == 16 && std::fabs(meanX - 2.0) < 1e-3 && gh::half_to_float(0x3c00) == 1.0f &&
                        gh::half_to_float(0xb800) == -0.5f;
        std::printf(
            "d3d12 multiview gate ghost velocity: rebuilt %.4f,%.4f (want 0.05,0); texels %llu, zero %llu, compared "
            "%llu, disagreeing %llu (want 16), their mean offset %.3f eye px (want 2) -> %s\n",
            at[0], at[1], static_cast<unsigned long long>(v.texels), static_cast<unsigned long long>(v.zero),
            static_cast<unsigned long long>(v.compared), static_cast<unsigned long long>(v.disagree), meanX,
            ok ? "PASS" : "CHECK");
        const gh::Velocity today{};  // (today's probe: no velocity check)
        std::printf("d3d12 multiview gate ghost velocity control: today's probe, disagreeing %llu -> %s\n",
                    static_cast<unsigned long long>(today.disagree),
                    today.disagree == 16 ? "CHECK" : "FAIL as it must");
        check(ok, "ghost velocity: ACE's velocity against the camera motion rebuilt from depth and the packing rows");
    }

    // Our writes to slice 0 of a room: which slice a subresource names (one mip and 8 mips, a stencil plane), and a
    // view's slices. Control: today's probe audits nothing (a slice-0 write of ours goes uncounted).
    {
        const bool ok = gh::slice_of(0, 1, 2) == 0 && gh::slice_of(1, 1, 2) == 1 && gh::slice_of(8, 8, 2) == 1 &&
                        gh::slice_of(7, 8, 2) == 0 && gh::slice_of(16, 8, 2) == 0 && gh::slice_of(25, 8, 2) == 1 &&
                        !gh::view_covers_slice0(true, true, 1, 1) && gh::view_covers_slice0(true, true, 0, 2) &&
                        gh::view_covers_slice0(false, false, 0, 0);
        std::printf(
            "d3d12 multiview gate ghost slice 0 audit: slices of subresources 0,1 (1 mip) %u,%u, 7,8 (8 mips) %u,%u, "
            "16,25 (plane 1) %u,%u; a slice-1 view covers slice 0 %d -> %s\n",
            gh::slice_of(0, 1, 2), gh::slice_of(1, 1, 2), gh::slice_of(7, 8, 2), gh::slice_of(8, 8, 2),
            gh::slice_of(16, 8, 2), gh::slice_of(25, 8, 2), gh::view_covers_slice0(true, true, 1, 1),
            ok ? "PASS" : "CHECK");
        check(ok, "ghost slice 0 audit: a subresource's slice and a view's slices");
    }
}

// A twin's screen-mask record beside its shaders in the cache: a hit keeps what the rules did; a damaged record (a slot
// that isn't its index's, a reg past 4096, a cut file) is no hit: the twin is made again.
void mask_cache_checks() {
    constexpr char kTriVs[] = R"(
struct O { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    const float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.tc = p;
    return o;
})";
    constexpr char kShadowPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
SamplerState samPoint : register(s0);
float2 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float4 w = mul(inverseViewProjection, float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1));
    return float2(w.x / w.w < edge.x ? 1 : 0, w.y / w.w);
})";
    std::string err;
    const auto vs = dxil::compile_hlsl(kTriVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
    const auto ps = dxil::compile_hlsl(kShadowPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    const D3D12_SHADER_BYTECODE v{vs.data(), vs.size()}, p{ps.data(), ps.size()};
    const std::wstring dir = proc_temp(L"mv12-mask-cache");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const mv::TwinShaders made = mv::twin_shaders(v, p, 999, 0, dir, true, true);
    const mv::TwinShaders hit = mv::twin_shaders(v, p, 999, 0, dir, true, true);
    const std::filesystem::path rec =
        std::filesystem::path(dir) /
        (mv::twin_cache_key(v, p, 999, 0, mv::kTwinRewriteVersion, true, true) + ".masks.txt");
    int damagedHits = 0;
    for (const char* bad :
         {"reads 1\n0 0 90 0 0 0 7\nproducer 1\nmapped 1 0\nunmapped 0\nwhy \n",
          "reads 1\n0 0 5000 0 0 0 0\nproducer 1\nmapped 1 0\nunmapped 0\nwhy \n", "reads 0\nproducer"}) {
        std::ofstream(rec, std::ios::binary | std::ios::trunc) << bad;
        const mv::TwinShaders again = mv::twin_shaders(v, p, 999, 0, dir, true, true);
        damagedHits += again.fromCache ? 1 : 0;
    }
    const bool ok = made.why.empty() && made.producer && !made.fromCache && hit.fromCache && hit.producer &&
                    hit.producerMapped == made.producerMapped && damagedHits == 0;
    std::printf(
        "d3d12 multiview gate screen masks cache: made producer=%d, hit=%d producer=%d, damaged records taken=%d "
        "of 3 -> %s\n",
        made.producer ? 1 : 0, hit.fromCache ? 1 : 0, hit.producer ? 1 : 0, damagedHits, ok ? "PASS" : "CHECK");
    check(ok, "screen masks: the twin cache keeps the rules' record; a damaged record is no hit (made again)");
}

}  // namespace mv12test
