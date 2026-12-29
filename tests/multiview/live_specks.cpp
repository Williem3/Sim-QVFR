// Live eyes under MSAA through the real hooks (engine/d3d12_multiview_specks.h): the game's MSAA resolve's output, a
// texture of the atlas's size that isn't a room, set to 0 outside the region (ace_multiview_live_resolve_clear).
// (recon: ace/four-views-msaa-live-specks)
#include "multiview/live_specks.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

#include "engine/d3d12_multiview_specks.h"

namespace mv12test {

// The resolve's shape (its output at the thread's pixel, u0; the scene, depth and history t0-t2 bound, unread here).
constexpr char kResolveLike[] = R"(
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> history : register(t2);
RWTexture2D<float4> output : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) { output[id] = float4(1, 1, 1, 1); })";

// At 50%: the output's mips 0 and 1 hold 9 everywhere (garbage) before the pass; the pass writes 1 in the region of
// mip 0. With the key at 1: outside the region 0 in both mips, the region's mip 0 1, mip 1's region kept (the pass
// doesn't write it); a second pass at the same region with 9 written again outside: kept (once per region change),
// with the key at 2: 0 again; made again at the same address with the same desc, at 1: cleared again. Control: the
// key 0, the garbage stays outside.
void live_resolve_clear_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = {2, ranges};
    const std::vector<uint8_t> rootBlob = serialize({1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    mv::live_eyes_for_tests(true);
    mv::set_stages(mv::kStagePost, true);  // (as ACE's mod starts it: the lists' barriers followed, each mip's state)
    std::string err;
    const auto cs = dxil::compile_hlsl(kResolveLike, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const uint64_t hash = mv::live_hash(cs.data(), cs.size());
    mv::LiveRule keep;
    keep.stage = mv::kLiveStageCs, keep.shader = hash, keep.rows = 1, keep.op = mv::kLiveKeep;
    mv::set_live_constants({keep});
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pso));
    mv::live_resolve_pipe_for_tests(pso.Get(), 0, 1, 2, 0);
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rbh{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC od{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kAtlasW,
                                 kEye,
                                 1,
                                 2,
                                 DXGI_FORMAT_R32G32B32A32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    // (placed in a heap of its own, as a game's transient textures: the core leaves those as made, no room)
    ComPtr<ID3D12Resource> out, back;
    ComPtr<ID3D12Heap> place;
    const D3D12_RESOURCE_ALLOCATION_INFO ai = r.device->GetResourceAllocationInfo(0, 1, &od);
    const D3D12_HEAP_DESC hdesc{ai.SizeInBytes, def, ai.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
    r.device->CreateHeap(&hdesc, IID_PPV_ARGS(&place));
    if (place)
        r.device->CreatePlacedResource(place.Get(), 0, &od, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                       IID_PPV_ARGS(&out));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2] = {};
    UINT64 total = 0;
    r.device->GetCopyableFootprints(&od, 0, 2, 0, fp, nullptr, nullptr, &total);
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&back));
    const bool notRoom = out && !mv::is_room(out.Get());
    // The table (3 null SRVs, the output's mip 0 UAV) and each mip's UAV for the garbage clear, twice: shader-visible
    // and CPU-only, as ClearUnorderedAccessViewFloat wants.
    ComPtr<ID3D12DescriptorHeap> heap, cpuHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap));
    const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto both = [&](UINT i, const std::function<void(D3D12_CPU_DESCRIPTOR_HANDLE)>& make) {
        D3D12_CPU_DESCRIPTOR_HANDLE a = heap->GetCPUDescriptorHandleForHeapStart(),
                                    b = cpuHeap->GetCPUDescriptorHandleForHeapStart();
        a.ptr += i * step, b.ptr += i * step;
        make(a);
        make(b);
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
    nullSrv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullSrv.Texture2D.MipLevels = 1;
    for (UINT i = 0; i < 3; ++i)
        both(i, [&](D3D12_CPU_DESCRIPTOR_HANDLE h) { r.device->CreateShaderResourceView(nullptr, &nullSrv, h); });
    auto output_views = [&]() {  // (the output's UAVs, made again with it)
        for (UINT mip = 0; mip < 2; ++mip) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uv.Texture2D.MipSlice = mip;
            both(3 + mip, [&](D3D12_CPU_DESCRIPTOR_HANDLE h) {
                r.device->CreateUnorderedAccessView(out.Get(), nullptr, &uv, h);
            });
        }
    };
    output_views();
    auto handles = [&](UINT i, D3D12_GPU_DESCRIPTOR_HANDLE& gh, D3D12_CPU_DESCRIPTOR_HANDLE& ch) {
        gh = heap->GetGPUDescriptorHandleForHeapStart();
        ch = cpuHeap->GetCPUDescriptorHandleForHeapStart();
        gh.ptr += i * step, ch.ptr += i * step;
    };
    std::vector<float> mip0, mip1;
    auto pass = [&]() {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        const float nine[4] = {9, 9, 9, 9};
        for (UINT mip = 0; mip < 2; ++mip) {
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            D3D12_CPU_DESCRIPTOR_HANDLE ch;
            handles(3 + mip, gh, ch);
            r.list->ClearUnorderedAccessViewFloat(gh, ch, out.Get(), nine, 0, nullptr);
        }
        D3D12_RESOURCE_BARRIER b[3] = {};
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b[0].UAV.pResource = out.Get();
        b[1].Transition = {out.Get(), 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};  // (mip 1's state known in the list)
        b[2].Transition = {out.Get(), 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        r.list->ResourceBarrier(3, b);
        r.list->SetComputeRootSignature(root.Get());
        r.list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
        D3D12_RESOURCE_BARRIER c{};
        c.Transition = {out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &c);
        for (UINT mip = 0; mip < 2; ++mip) {
            const D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp[mip]}};
            D3D12_TEXTURE_COPY_LOCATION src{out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            src.SubresourceIndex = mip;
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        std::swap(c.Transition.StateBefore, c.Transition.StateAfter);
        r.list->ResourceBarrier(1, &c);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        uint8_t* m = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(&m));
        for (UINT mip = 0; mip < 2; ++mip) {
            std::vector<float>& px = mip ? mip1 : mip0;
            const UINT w = kAtlasW >> mip, h = kEye >> mip;
            px.assign(static_cast<size_t>(w) * h, 0);
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x)
                    px[static_cast<size_t>(y) * w + x] = reinterpret_cast<const float*>(
                        m + fp[mip].Offset + static_cast<size_t>(y) * fp[mip].Footprint.RowPitch)[x * 4];
        }
        back->Unmap(0, nullptr);
    };
    // Texels inside the region (2 x w by h at the mip) not `inside`, and outside not `outside`.
    auto wrong = [&](const std::vector<float>& px, UINT mip, UINT w, UINT h, float inside, float outside) {
        const UINT mw = kAtlasW >> mip, mh = kEye >> mip, rw = (2 * w) >> mip, rh = h >> mip;
        int n = 0;
        for (UINT y = 0; y < mh; ++y)
            for (UINT x = 0; x < mw; ++x)
                n += px[static_cast<size_t>(y) * mw + x] != (x < rw && y < rh ? inside : outside);
        return n;
    };
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, 0.5, 0.5);
    mv::set_live_specks(false, 1, false);
    mv::set_eye_region(0.5, 0.5);
    mv::frame_from(g, 3.0, 0);
    pass();                    // (the first frame of a share)
    mv::set_eye_region(1, 1);  // (back to the launch size and live again: a region change, the clear due)
    mv::frame_from(g, 3.0, 0);
    pass();
    mv::set_eye_region(0.5, 0.5);
    mv::frame_from(g, 3.0, 0);
    pass();
    const int w0 = wrong(mip0, 0, le.w, le.h, 1, 0), w1 = wrong(mip1, 1, le.w, le.h, 9, 0);
    const bool said = !log_last_here("live resolve clear:").empty();
    mv::frame_from(g, 3.0, 0);
    pass();  // (the same region: not due again; the 9s written again outside stay)
    const int once = wrong(mip0, 0, le.w, le.h, 1, 9);
    mv::set_live_specks(false, 2, false);
    mv::frame_from(g, 3.0, 0);
    pass();
    const int every = wrong(mip0, 0, le.w, le.h, 1, 0);
    // Made again at the same address with the same desc (as after a live MSAA switch), the key at 1: cleared again
    // though the region and desc are the same. The creation hook's call for it (forget_address -> live_specks_made)
    // made here on the texture itself: an allocator needn't give a released address back, so recreating can't be
    // relied on to reach it. First the same texture at 1, nothing made: kept (not due); then made again: cleared.
    mv::set_live_specks(false, 1, false);
    mv::frame_from(g, 3.0, 0);
    pass();
    const int notMade = wrong(mip0, 0, le.w, le.h, 1, 9);
    mv::live_resolve_made_for_tests(out.Get());
    mv::frame_from(g, 3.0, 0);
    pass();
    const int remade = wrong(mip0, 0, le.w, le.h, 1, 0);
    const bool sameAddress = notMade == 0;
    const int errs = errors("live resolve clear");
    const bool ok =
        notRoom && w0 == 0 && w1 == 0 && once == 0 && every == 0 && said && sameAddress && remade == 0 && errs == 0;
    std::printf(
        "d3d12 multiview gate live-resolve clear 50%%: output %ux%u (not a room=%d), garbage outside after the clear: "
        "mip 0 wrong=%d, mip 1 wrong=%d; named=%d; the same region again (once per change): garbage kept as designed "
        "wrong=%d; every frame (2): wrong=%d; made again at the same address at 1 (kept before it was made again=%d): "
        "wrong=%d; "
        "debug errors=%d -> %s\n",
        kAtlasW, kEye, notRoom ? 1 : 0, w0, w1, said ? 1 : 0, once, every, sameAddress ? 1 : 0, remade, errs,
        ok ? "PASS" : "CHECK");
    check(ok, "live resolve clear: the resolve's output outside the region 0 in each mip whose state is known");
    mv::set_live_specks(false, 0, false);
    mv::frame_from(g, 3.0, 0);
    pass();
    const int kept = wrong(mip0, 0, le.w, le.h, 1, 9);
    std::printf(
        "d3d12 multiview gate live-resolve clear control: the key 0, the garbage outside kept wrong=%d; the same "
        "texture "
        "not made again at 1 (above): kept wrong=%d -> %s\n",
        kept, once, kept == 0 && once == 0 ? "FAIL as it must" : "CHECK");
    check(kept == 0, "live resolve clear: the control: with the key off the garbage outside stays");
    if (!ok) log_print("d3d12 multiview: live resolve clear", 0);
    errors("live resolve clear controls");
    mv::set_live_specks(false, 0, false);  // (the default)
    mv::live_resolve_pipe_for_tests(pso.Get(), ~0u, 0, 0, 0);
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
