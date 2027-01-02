// Focus screen masks from a compute mask producer's dispatches, and the screen mask gates.
#include "multiview/screen_mask_ao.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/screen_mask_run.h"

namespace mv12test {

// ---- focus screen masks: a compute mask producer's dispatches named (WARP, real hooks, the debug layer) ----
// A screen-space AO pass in compute (dxil_rewrite_test's, nothing of any game's layout) dispatched once per eye into a
// half-resolution mask (not a room), reading an atlas-size depth that is a room and was bound as the depth target,
// through a root CBV and a table (t0, u0); a blur after it on the same list. Asserted on the lines the core logs: the
// producer's (its threads, groups, dispatch index, list, root CBV address, u0 not a room and stored, t0 the depth room
// sampled), the one after it, its constant-buffer row 8 read back (rcpSize), and two dispatches a frame. Control: the
// same frames with the masks off: no line.
void ao_dispatch_checks(Run& r, const std::function<int(const char*)>& errors) {
    constexpr char kAoCs[] = R"(
cbuffer Data : register(b0) {
    float4x4 projection; float4x4 inverseProjection; float2 rcpSize; float radius; float pad0;
    float2 dispatchOffset; float2 pad1;
};
Texture2D<float> depth : register(t0);
SamplerState s : register(s0);
RWTexture2D<float> ao : register(u0);
float3 position_at(float2 uv, float z) {
    const float4 p = mul(inverseProjection, float4(uv.x * 2 - 1, -(uv.y * 2 - 1), z, 1));
    return p.xyz / p.w;
}
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 px = uint2(float2(id.xy) + dispatchOffset);
    const float2 uv = (float2(px * 2) + 0.5) * rcpSize;
    const float z = depth.SampleLevel(s, uv, 0);
    const float3 c = position_at(uv, z);
    float occ = 0;
    for (int i = 0; i < 4; ++i) {
        const float2 o = float2(i & 1 ? radius : -radius, i & 2 ? radius : -radius) * rcpSize;
        const float3 q = position_at(uv + o, depth.SampleLevel(s, uv + o, 0));
        occ += saturate(dot(normalize(q - c), float3(0, 0, -1)));
    }
    ao[px] = 1 - occ * 0.25;
})";
    constexpr char kBlurCs[] = R"(
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    dst[id.xy] = (src[id.xy] + src[id.xy + uint2(1, 0)]) * 0.5;
})";
    std::string err;
    const std::vector<std::wstring> csArgs{L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto aoCs = dxil::compile_hlsl(kAoCs, csArgs, &err), blurCs = dxil::compile_hlsl(kBlurCs, csArgs, &err);
    if (aoCs.empty() || blurCs.empty()) {
        std::printf("d3d12 multiview gate screen masks ao dispatch: shaders not compiled (%s) -> CHECK\n", err.c_str());
        check(false, "screen masks ao dispatch: the test's shaders compile");
        return;
    }
    D3D12_STATIC_SAMPLER_DESC point{};
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    point.MaxLOD = D3D12_FLOAT32_MAX;
    const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                              {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {2, ranges};
    const auto blob = serialize({2, p, 1, &point, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root));
    // Depth (atlas size: a room), bound as the depth target; the mask at half resolution (never a room); constants.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC dd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R32_TYPELESS,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE dc{};
    dc.Format = DXGI_FORMAT_D32_FLOAT;
    dc.DepthStencil.Depth = 1;
    ComPtr<ID3D12Resource> depthTex, mask, blurred, cb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                      IID_PPV_ARGS(&depthTex));
    D3D12_RESOURCE_DESC md = dd;
    md.Width = kAtlasW / 2;
    md.Height = kEye / 2;
    md.Format = DXGI_FORMAT_R32_FLOAT;
    md.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&mask));
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&blurred));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 512, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    const float rcp[2] = {1.0f / kAtlasW, 1.0f / kEye};
    {
        float* c = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&c));
        for (int e = 0; e < 2; ++e) {  // per eye: the inverse projection identity, rcpSize, the eye's dispatch offset
            float* q = c + e * 64;
            std::memset(q, 0, 256);
            for (int i = 0; i < 4; ++i) q[(4 + i) * 4 + i] = 1;
            q[32] = rcp[0], q[33] = rcp[1], q[34] = 1, q[35] = 0;
            q[36] = static_cast<float>(e * kEye / 2), q[37] = 0;
        }
        cb->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> heap, dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC dsd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    r.device->CreateDescriptorHeap(&dsd, IID_PPV_ARGS(&dsvs));
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpuAt = [&](UINT i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T{i} * inc;
        return h;
    };
    auto gpuAt = [&](UINT i) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64{i} * inc;
        return h;
    };
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateDepthStencilView(depthTex.Get(), &dv, dsv);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    r.device->CreateShaderResourceView(depthTex.Get(), &sv, cpuAt(0));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    r.device->CreateUnorderedAccessView(mask.Get(), nullptr, &uv, cpuAt(1));
    r.device->CreateShaderResourceView(mask.Get(), &sv, cpuAt(2));  // (the blur: the mask in, ours out)
    r.device->CreateUnorderedAccessView(blurred.Get(), nullptr, &uv, cpuAt(3));
    mv::Geometry g;
    g.box = 0.25;
    struct AoRun {
        std::vector<std::string> lines;
        int errors = 0;
    };
    auto run = [&](bool on) {
        AoRun out;
        mv::set_post_chain(false);
        mv::set_stages(mv::kStagePost | mv::kStagePerEye, false);
        mv::set_screen_masks(on);
        mv::screen_mask_ao_lines();  // (an earlier run's let go)
        // The pipelines made with the masks on (their compute shaders recognised on the worker from then on).
        auto make = [&](const std::vector<uint8_t>& code) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = root.Get();
            d.CS = {code.data(), code.size()};
            ComPtr<ID3D12PipelineState> pso;
            r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
            return pso;
        };
        const ComPtr<ID3D12PipelineState> aoPso = make(aoCs), blurPso = make(blurCs);
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        bool values = false;
        for (int f = 0; f < 400 && std::chrono::steady_clock::now() < by; ++f) {
            mv::frame_from(g, 4.0, 0);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            ID3D12GraphicsCommandList* l = r.list.Get();
            ID3D12DescriptorHeap* hs[] = {heap.Get()};
            l->SetDescriptorHeaps(1, hs);
            l->OMSetRenderTargets(0, nullptr, FALSE, &dsv);  // (the depth target: the room the AO's depth is)
            l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &b);
            l->SetComputeRootSignature(root.Get());
            l->SetPipelineState(aoPso.Get());
            l->SetComputeRootDescriptorTable(1, gpuAt(0));
            for (int e = 0; e < 2; ++e) {  // (one per eye: its half of the mask)
                l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
                l->Dispatch(kEye / 2 / 16, kEye / 2 / 16, 1);
            }
            D3D12_RESOURCE_BARRIER m{};
            m.Transition = {mask.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &m);
            l->SetPipelineState(blurPso.Get());
            l->SetComputeRootDescriptorTable(1, gpuAt(2));
            l->Dispatch(kAtlasW / 2 / 8, kEye / 2 / 8, 1);
            std::swap(m.Transition.StateBefore, m.Transition.StateAfter);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            const D3D12_RESOURCE_BARRIER back[2] = {m, b};
            l->ResourceBarrier(2, back);
            l->Close();
            ID3D12CommandList* ls[] = {l};
            r.queue->ExecuteCommandLists(1, ls);
            r.wait();
            for (std::string& x : mv::screen_mask_ao_lines()) {
                values = values || x.find("ao cb values") != std::string::npos;
                out.lines.push_back(std::move(x));
            }
            if (!on && f >= 12) break;
            // (a second over: the per-frame line; the values read back)
            if (on && values && f > 12 && std::any_of(out.lines.begin(), out.lines.end(), [](const std::string& x) {
                    return x.find("per frame") != std::string::npos;
                }))
                break;
            if (on) std::this_thread::sleep_for(std::chrono::milliseconds(values ? 50 : 10));
        }
        out.errors = errors(on ? "screen masks ao dispatch on" : "screen masks ao dispatch off");
        mv::set_screen_masks(false);
        return out;
    };
    const AoRun on = run(true), off = run(false);
    auto find = [](const std::vector<std::string>& lines, const char* what) -> std::string {
        for (const std::string& x : lines)
            if (x.find(what) != std::string::npos) return x;
        return {};
    };
    auto has = [](const std::string& x, const std::string& what) { return x.find(what) != std::string::npos; };
    char cbText[64];
    std::snprintf(cbText, sizeof(cbText), "root CBV b0 space0 va 0x%llx",
                  static_cast<unsigned long long>(cb->GetGPUVirtualAddress()));
    const std::string producer = find(on.lines, "ao dispatch: producer"), after = find(on.lines, "1 after producer"),
                      values = find(on.lines, "ao cb values"), perFrame = find(on.lines, "per frame");
    const bool producerOk =
        has(producer, "16x16x1 threads") && has(producer, "groups 2x2x1 (32x32 threads)") &&
        has(producer, "dispatch #1 of a direct list") && has(producer, cbText) && has(producer, "u0 space0: ") &&
        has(producer, "(not a room) [stored at the thread's pixel]") &&
        has(producer, "the depth room last bound as a depth target) [sampled at the thread's UV]") &&
        has(producer, "cb values copied");
    const bool afterOk =
        has(after, "8x8x1 threads") && has(after, "dispatch #3 of a direct list") && has(after, "groups 8x4x1");
    float r8[4] = {-1, -1, -1, -1};
    const size_t at = values.find(" r8 = (");
    if (at != std::string::npos) sscanf_s(values.c_str() + at, " r8 = (%f, %f, %f, %f", &r8[0], &r8[1], &r8[2], &r8[3]);
    const bool valuesOk = r8[0] == rcp[0] && r8[1] == rcp[1] && r8[2] == 1.0f && !has(values, " r12 ") &&
                          !has(values, " r13 ");  // (rows 12, 13 past what it reads: never copied)
    const bool perFrameOk = has(perFrame, ": 2 to 2 a frame");
    const bool pass = producerOk && afterOk && valuesOk && perFrameOk && on.errors == 0;
    std::printf(
        "d3d12 multiview gate screen masks ao dispatch: lines=%zu producer=%d after=%d r8=%g,%g,%g (rcpSize %g,%g, "
        "radius 1) per_frame=%d debug_errors=%d -> %s\n",
        on.lines.size(), producerOk, afterOk, r8[0], r8[1], r8[2], rcp[0], rcp[1], perFrameOk, on.errors,
        pass ? "PASS" : "CHECK (see the lines below)");
    if (!pass)
        for (const std::string& x : on.lines) std::printf("  %s\n", x.c_str());
    else
        for (const std::string* x : {&producer, &after, &values, &perFrame}) std::printf("  line: %s\n", x->c_str());
    std::printf(
        "d3d12 multiview gate screen masks ao dispatch control: the masks off, lines=%zu debug_errors=%d -> %s\n",
        off.lines.size(), off.errors, off.lines.empty() ? "FAIL as it must" : "CHECK (lines with the masks off)");
    check(
        pass && off.lines.empty() && off.errors == 0,
        "screen masks: a compute mask producer's dispatch named with its threads, groups, list, root CBV, UAV (not a "
        "room, stored) and depth room (sampled); the dispatch after it; its rows read back; two a frame; nothing with "
        "the masks off");
}

void screen_mask_checks(Run& r, const std::function<int(const char*)>& errors) {
    // (this thread's lines only: the log holds earlier runs too, and another process's when several run at once)
    const int changedStart = log_count_here("screen masks: mask texture changed");
    MaskCase c;
    c.on = false;
    const MaskRun off = screen_mask_run(r, errors, c);
    c.on = true;
    c.p6 = true;
    const MaskRun on = screen_mask_run(r, errors, c);
    c.p6 = false;
    const int changed0 = log_count_here("screen masks: mask texture changed") - changedStart;  // (one texture: none)
    MaskCase st;
    st.stereo = st.linear = st.inFlight = st.churn = true;
    const MaskRun ace = screen_mask_run(r, errors, st);
    const int changed1 = log_count_here("screen masks: mask texture changed") - changedStart;  // (made again: named)
    const bool changedOk = changed1 > changed0;
    std::printf("d3d12 multiview gate screen masks texture changed: the mask made again at its index, lines=%d -> %s\n",
                changed1 - changed0, changedOk ? "PASS" : "CHECK");
    if (changedOk) std::printf("     log: %s\n", log_last_here("screen masks: mask texture changed").c_str());
    std::printf(
        "d3d12 multiview gate screen masks texture changed control: one texture at the index throughout, lines=%d -> "
        "%s\n",
        changed0, changed0 == 0 ? "FAIL as it must" : "CHECK (named without a change)");
    check(changedOk && changed0 == 0,
          "screen masks: the texture behind a mask index named again when it changes, never while it stays");
    MaskCase aa;  // ACE's under MSAA, its lists recorded apart
    aa.msaa = true;
    const MaskRun msaa = screen_mask_run(r, errors, aa);
    aa.fillOwnList = false;
    const MaskRun msaaBefore = screen_mask_run(r, errors, aa);
    MaskCase nr;
    nr.nonRoomDepth = true;
    const MaskRun nonRoom = screen_mask_run(r, errors, nr);
    MaskCase at;  // ACE's tail: its heap near the device's limit leaves 576; the post load in flight beside the masks
    at.tail = 576;
    at.inFlight = true;
    at.postPasses = 40;
    const MaskRun aceTail = screen_mask_run(r, errors, at);
    MaskCase tight = at;  // the control: a tail of 128, no room for our tables beside post's share
    tight.tail = 128;
    const MaskRun smallTail = screen_mask_run(r, errors, tight);
    // Focus textures (density 6: 96 a view, the eye 64): the mask's focus views drawn into its room's focus texture (and
    // a half-resolution mask's into ours, one slice of their size), the materials' reads at SV_Position / k scaled to
    // the store by rows 3.w, 5.w. Control: the scale left at 1 (the atlas's size taken for the store's).
    MaskCase ftc;
    ftc.focusTextures = true;
    ftc.density = 6.0;
    const MaskRun ftOn = screen_mask_run(r, errors, ftc);
    // Live eyes (ACE's deferredShadows path): the producer's uvScaleAndOffset ruled, the eyes drawn into the region,
    // its focus views drawn again by its per-eye twin: every focus pixel the launch size's analytic mask, in both homes
    // (slice 1, focus textures), at two shares and two focus sizes; wrong pixels by quadrant (a top-left-only mask shows).
    {
        int liveBad = 0;
        bool liveAll = true;
        // (slice 1: density 4 and 2, a view no larger than the eye; focus textures: 6 and 3; the material per eye and
        // stereo, as ACE's scene draws)
        for (const bool home : {false, true})
            for (const double share : {0.86, 0.43})
                for (const double density : {4.0, 2.0}) {
                    MaskCase lc;
                    lc.focusTextures = true;
                    lc.density = home ? density * 1.5 : density;
                    lc.live = share;
                    lc.stereo = share < 0.5;
                    lc.normals = !lc.stereo;  // (ACE's: the producer reads normals at the eye-atlas UV too)
                    const MaskRun m = screen_mask_run(r, errors, lc);
                    std::printf(
                        "     live mask: %s, share %.0f%%, density %.1f, material %s: live=%d, focus wrong=%d of %u "
                        "(quadrants %d %d / %d %d), errors=%d\n",
                        home ? "focus textures" : "slice 1", share * 100, lc.density, lc.stereo ? "stereo" : "per eye",
                        m.liveOn ? 1 : 0, m.focusWrong, m.pixels, m.quadWrong[0], m.quadWrong[1], m.quadWrong[2],
                        m.quadWrong[3], m.errors);
                    liveBad += m.focusWrong < 0 ? 1 : m.focusWrong;
                    liveAll = liveAll && m.liveOn && m.pixels > 0 && m.errors == 0;
                }
        const bool liveOk = liveAll && liveBad == 0;
        std::printf(
            "d3d12 multiview gate screen masks live: the producer's focus views at the launch size's mask while the "
            "eyes are live, both homes, 2 shares, 2 focus sizes: wrong=%d, all live=%d -> %s\n",
            liveBad, liveAll ? 1 : 0, liveOk ? "PASS" : "CHECK");
        check(liveOk, "screen masks: the producer's focus views equal the launch size's while the eyes are live");
    }
    // Live eyes, no slot resolved (the producer refused: ACE's MSAA with focus textures, its depth pyramid at b0 90.x
    // under DLAA): the focus views take the game's read of the eyes' mask by its index, at their pixel mapped to the
    // eyes'. While live that texture holds the eyes packed into the region: each focus pixel must be the eye mask at
    // the atlas pixel x the share, in both homes, at 60% and 28%. "screen masks live" didn't cover it: there the slot
    // is resolved and our table's read stands in. Control: the same pixels against the launch layout's eye pixel.
    {
        int bad = 0, liveAll = 1, controlWrong = 0;
        for (const bool home : {false, true})
            for (const double share : {0.6, 0.28}) {
                MaskCase lc;
                lc.nonRoomDepth = true;
                lc.focusTextures = true;
                lc.density = home ? 6.0 : 4.0;
                lc.live = share;
                lc.stereo = share < 0.5;
                const MaskRun m = screen_mask_run(r, errors, lc);
                const int allowed = m.pixels / 500;  // (a texel's edge the float maths puts a pixel either side of)
                const bool ok =
                    m.liveOn && m.refused > 0 && m.magnifiedWrong >= 0 && m.magnifiedWrong <= allowed && m.errors == 0;
                std::printf(
                    "     live unresolved: %s, share %.0f%%, material %s: live=%d, refused=%llu, focus pixels "
                    "not the packed eye mask=%d of %u (allowed %d), not the launch layout's=%d, errors=%d\n",
                    home ? "focus textures" : "slice 1", share * 100, lc.stereo ? "stereo" : "per eye",
                    m.liveOn ? 1 : 0, static_cast<unsigned long long>(m.refused), m.magnifiedWrong, m.pixels, allowed,
                    m.launchLayoutWrong, m.errors);
                bad += ok ? 0 : 1;
                liveAll &= m.liveOn ? 1 : 0;
                controlWrong += m.launchLayoutWrong > allowed ? 1 : 0;
            }
        std::printf(
            "d3d12 multiview gate screen masks live unresolved: the game's read of the eye mask in the focus "
            "views at the packed eye pixel, both homes, 60%% and 28%%: runs wrong=%d, all live=%d -> %s\n",
            bad, liveAll, bad == 0 && liveAll ? "PASS" : "CHECK (see the lines above)");
        std::printf(
            "d3d12 multiview gate screen masks live unresolved control: the same pixels against the launch "
            "layout's eye pixel: runs unlike it=%d of 4 -> %s\n",
            controlWrong, controlWrong == 4 ? "FAIL as it must" : "CHECK (the comparison can't tell)");
        check(bad == 0 && liveAll, "screen masks: live, no slot resolved: the focus views read the packed eye mask");
        check(controlWrong == 4, "screen masks: live, no slot resolved: the control tells the launch layout apart");
    }
    // [experiment] ace_multiview_live_mask_fix, switched live in one device: 0 gives the behaviour before the fix (the
    // focus views' unresolved reads at the launch layout: the gate above fails as its control does), 1 again passes.
    {
        auto runs = [&](bool fix, int& packedBad, int& launchLike) {
            mv::set_live_mask_fix(fix);
            packedBad = launchLike = 0;
            for (const bool home : {false, true})
                for (const double share : {0.6, 0.28}) {
                    MaskCase lc;
                    lc.nonRoomDepth = true;
                    lc.focusTextures = true;
                    lc.density = home ? 6.0 : 4.0;
                    lc.live = share;
                    lc.stereo = share < 0.5;
                    const MaskRun m = screen_mask_run(r, errors, lc);
                    const int allowed = m.pixels / 500;
                    packedBad +=
                        m.liveOn && m.magnifiedWrong >= 0 && m.magnifiedWrong <= allowed && m.errors == 0 ? 0 : 1;
                    launchLike += m.liveOn && m.launchLayoutWrong <= allowed && m.errors == 0 ? 1 : 0;
                }
        };
        const int offLines0 = log_count("d3d12 multiview: live mask fix: in force: off (ace_multiview_live_mask_fix=0"),
                  onLines0 = log_count("d3d12 multiview: live mask fix: in force: on (ace_multiview_live_mask_fix=1");
        int offBad = 0, offLaunch = 0, onBad = 0, onLaunch = 0;
        runs(false, offBad, offLaunch);
        runs(true, onBad, onLaunch);
        const int offLines = log_count("d3d12 multiview: live mask fix: in force: off (ace_multiview_live_mask_fix=0") -
                             offLines0,
                  onLines = log_count("d3d12 multiview: live mask fix: in force: on (ace_multiview_live_mask_fix=1") -
                            onLines0;
        const bool ok = onBad == 0 && offLines == 1 && onLines == 1;
        std::printf(
            "d3d12 multiview gate screen masks live mask fix key: 1 -> 0 -> 1 in one device, with 1 runs wrong=%d, "
            "lines off=%d on=%d -> %s\n",
            onBad, offLines, onLines, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate screen masks live mask fix key control: with 0 runs wrong=%d of 4, at the launch "
            "layout=%d of 4 -> %s\n",
            offBad, offLaunch, offBad == 4 && offLaunch == 4 ? "FAIL as it must" : "CHECK");
        check(ok && offBad == 4 && offLaunch == 4,
              "screen masks: ace_multiview_live_mask_fix=0 reads the unresolved masks at the launch layout, 1 at the "
              "live share, switched live");
    }
    // The shadow dump ([experiment] ace_multiview_shadow_dump): read where each state is known by construction, every
    // shot read in both homes, live and at the launch size. Control: no producer drawing for the focus views (the masks
    // off): the after-frame dump, whose states after the list aren't known here, says "not read".
    {
        const int dumpLog = log_print("d3d12 multiview: shadow dump", 1 << 30);  // (its lines printed on a CHECK)
        int bad = 0, files = 0;
        for (const bool home : {false, true})
            for (const double share : {0.0, 0.6}) {
                MaskCase dc;
                dc.focusTextures = true;
                dc.density = home ? 6.0 : 4.0;
                dc.live = share;
                dc.normals = true;
                dc.dump = true;
                const MaskRun m = screen_mask_run(r, errors, dc);
                std::printf("     shadow dump: %s, %s: written=%d not read=%d\n", home ? "focus textures" : "slice 1",
                            share > 0 ? "live" : "launch size", m.dumpWritten, m.dumpNotRead);
                // (7 pictures: the mask the eyes read and each focus view's, the depth likewise, the normals)
                bad += m.dumpNotRead != 0 || m.dumpWritten < 7 ? 1 : 0;
                files += m.dumpWritten;
            }
        MaskCase noProducer;  // (the dump read after the frame, as before, each state not known as in the drive)
        noProducer.focusTextures = true;
        noProducer.density = 4.0;
        noProducer.dump = true;
        noProducer.dumpAfterFrame = true;
        const MaskRun none = screen_mask_run(r, errors, noProducer);
        const bool ok = bad == 0;
        std::printf(
            "d3d12 multiview gate shadow dump: both homes, live and at the launch size: every shot read (runs with one "
            "not read or under 7 written=%d, written in all=%d) -> %s\n",
            bad, files, ok ? "PASS" : "CHECK");
        check(ok, "shadow dump: every shot read where its state is known");
        if (!ok) log_print("d3d12 multiview: shadow dump", dumpLog);
        std::printf(
            "d3d12 multiview gate shadow dump control: the after-frame dump, its states not known: not read=%d -> %s\n",
            none.dumpNotRead, none.dumpNotRead > 0 ? "FAIL as it must" : "CHECK");
        check(none.dumpNotRead > 0, "shadow dump: the control: states after the list unknown, said not read");
        // The producer refused for the focus views (ACE's MSAA with focus textures; here a depth that isn't a room):
        // the eye mask they read, read in the producer's own list after its eye draw; every shot read.
        MaskCase refused;
        refused.nonRoomDepth = true;
        refused.focusTextures = true;
        refused.density = 4.0;
        refused.live = 0.6;
        refused.dump = true;
        const MaskRun rf = screen_mask_run(r, errors, refused);
        const bool rfOk = rf.dumpNotRead == 0 && rf.dumpWritten >= 2;
        std::printf(
            "d3d12 multiview gate shadow dump refused: the producer refused, the eye mask, normals and slot "
            "textures read after its eye draw: written=%d not read=%d -> %s\n",
            rf.dumpWritten, rf.dumpNotRead, rfOk ? "PASS" : "CHECK");
        check(rfOk, "shadow dump: with the producer refused, the eye mask the focus views read is read");
        // Control: the read after the refused eye draw off (the dump as the MSAA drive ran it): the after-frame read,
        // its states unknown there, says "not read" (or writes nothing within the run).
        refused.dumpEyeOnlyOff = true;
        const MaskRun rc = screen_mask_run(r, errors, refused);
        const bool rcFails = rc.dumpNotRead > 0 || rc.dumpWritten < 2;
        std::printf(
            "d3d12 multiview gate shadow dump refused control: no read after the eye draw: written=%d not "
            "read=%d -> %s\n",
            rc.dumpWritten, rc.dumpNotRead, rcFails ? "FAIL as it must" : "CHECK (the rung can't tell)");
        check(rcFails, "shadow dump: the refused control reads nothing it can vouch for");
    }
    MaskCase ftHalfCase = ftc;
    ftHalfCase.halfRes = true;
    const MaskRun ftHalf = screen_mask_run(r, errors, ftHalfCase);
    MaskCase ftScaleCase = ftc;
    ftScaleCase.scaleOff = true;
    const MaskRun ftScale = screen_mask_run(r, errors, ftScaleCase);
    {
        const double analytic6 = kMaskEdgePx / kEye, half6 = 0.5 / 6.0 / kEye;
        auto ftGood = [&](const MaskRun& m) {
            return m.focusWrong == 0 && m.eyesWrong == 0 && m.errors == 0 && !m.removed && m.pixels == 2u * 96 * 96 &&
                   (&m != &ftHalf || (m.hizWrong == 0 && m.hizPixels == 2u * 96 * 96)) &&
                   std::fabs(m.edge[0] - analytic6) <= half6 && std::fabs(m.edge[1] - analytic6) <= half6 &&
                   m.counts.producerDraws > 0 && m.counts.resolvedBits != 0;
        };
        for (const auto& [name, m] : {std::pair<const char*, const MaskRun*>{"room mask", &ftOn},
                                      std::pair<const char*, const MaskRun*>{"half resolution", &ftHalf}}) {
            std::printf(
                "d3d12 multiview gate focus-textures masks %s: producer_draws=%llu resolved_slots=%016llx "
                "focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f (analytic %.5f, a focus pixel %.5f) "
                "hiz_wrong=%d of %u errors=%d -> %s\n",
                name, static_cast<unsigned long long>(m->counts.producerDraws),
                static_cast<unsigned long long>(m->counts.resolvedBits), m->focusWrong, m->pixels, m->eyesWrong,
                m->edge[0], m->edge[1], analytic6, 2 * half6, m->hizWrong, m->hizPixels, m->errors,
                ftGood(*m) ? "PASS" : "CHECK (see the numbers)");
            const std::string what = std::string("focus textures: screen masks (") + name +
                                     "): the mask's focus views at the focus views' own size, read through the "
                                     "table at the store's UV; the eyes untouched";
            check(ftGood(*m), what.c_str());
        }
        std::printf(
            "d3d12 multiview gate focus-textures masks control: the store scale left at 1, focus_wrong=%d of %u "
            "edge_world=%.5f,%.5f -> %s\n",
            ftScale.focusWrong, ftScale.pixels, ftScale.edge[0], ftScale.edge[1],
            ftScale.focusWrong > 0 ? "FAIL as it must" : "CHECK (the scale changed nothing)");
        check(ftScale.focusWrong > 0, "focus textures: screen masks control, the atlas's size taken for the store's");
        // Focus groups with a screen-mask twin: the material one stereo ExecuteIndirect of two commands, each setting
        // its root CBV (the game's root signature with our parameters appended), grouped against per draw.
        MaskCase eiCase = ftc;
        eiCase.stereo = true;
        eiCase.indirect = true;
        const MaskRun eiGrp = screen_mask_run(r, errors, eiCase);
        eiCase.ungrouped = true;
        const MaskRun eiPer = screen_mask_run(r, errors, eiCase);
        int eiDiff = eiGrp.focusPx.size() == eiPer.focusPx.size() && !eiGrp.focusPx.empty() ? 0 : -1;
        for (size_t i = 0; eiDiff >= 0 && i < eiGrp.focusPx.size(); ++i) eiDiff += eiGrp.focusPx[i] != eiPer.focusPx[i];
        const bool eiOk = eiDiff == 0 && eiGrp.eyesWrong == eiPer.eyesWrong && eiGrp.focusWrong == eiPer.focusWrong &&
                          eiGrp.errors == 0 && eiPer.errors == 0 && !eiGrp.removed && eiGrp.grouped > 0 &&
                          eiGrp.keptIndirect == 0 && eiPer.grouped == 0 && eiGrp.counts.resolvedBits != 0;
        std::printf(
            "d3d12 multiview gate focus-group masks ei: focus differs %d (grouped/per draw focus_wrong %d/%d, "
            "eyes_wrong %d/%d), grouped draws=%llu kept_indirect=%llu, per draw grouped=%llu, resolved_slots=%016llx "
            "errors=%d/%d -> %s\n",
            eiDiff, eiGrp.focusWrong, eiPer.focusWrong, eiGrp.eyesWrong, eiPer.eyesWrong,
            static_cast<unsigned long long>(eiGrp.grouped), static_cast<unsigned long long>(eiGrp.keptIndirect),
            static_cast<unsigned long long>(eiPer.grouped), static_cast<unsigned long long>(eiGrp.counts.resolvedBits),
            eiGrp.errors, eiPer.errors, eiOk ? "PASS" : "CHECK (see the numbers)");
        // Control: grouped with the screen masks off (the twin's mask read is what the comparison sees).
        eiCase.ungrouped = false;
        eiCase.on = false;
        const MaskRun eiOff = screen_mask_run(r, errors, eiCase);
        int maskCtl = eiOff.focusPx.size() == eiGrp.focusPx.size() ? 0 : -1;
        for (size_t i = 0; maskCtl >= 0 && i < eiOff.focusPx.size(); ++i)
            maskCtl += eiOff.focusPx[i] != eiGrp.focusPx[i];
        std::printf(
            "d3d12 multiview gate focus-group masks ei control: grouped with the masks off, focus differs %d -> %s\n",
            maskCtl, maskCtl != 0 ? "FAIL as it must" : "CHECK (it matched)");
        check(eiOk && maskCtl != 0,
              "focus groups: a screen-mask twin's stereo ExecuteIndirect setting its root CBV, grouped exactly as per "
              "draw");
        // A mask index copied while a group is open (the material again through another buffer): the group drawn
        // first, then as per draw. Control: the same buffer again, nothing to copy, no group drawn for it.
        MaskCase twoCase = ftc;
        twoCase.stereo = true;
        twoCase.twoBuffers = true;
        const MaskRun twoGrp = screen_mask_run(r, errors, twoCase);
        twoCase.ungrouped = true;
        const MaskRun twoPer = screen_mask_run(r, errors, twoCase);
        twoCase.ungrouped = false;
        twoCase.sameBuffer = true;
        const MaskRun twoSame = screen_mask_run(r, errors, twoCase);
        int twoDiff = twoGrp.focusPx.size() == twoPer.focusPx.size() && !twoGrp.focusPx.empty() ? 0 : -1;
        for (size_t i = 0; twoDiff >= 0 && i < twoGrp.focusPx.size(); ++i)
            twoDiff += twoGrp.focusPx[i] != twoPer.focusPx[i];
        const bool twoOk = twoDiff == 0 && twoGrp.focusWrong == twoPer.focusWrong &&
                           twoGrp.eyesWrong == twoPer.eyesWrong && twoGrp.errors == 0 && twoPer.errors == 0 &&
                           !twoGrp.removed && twoGrp.grouped > 0 && twoGrp.oursFlushes > 0 &&
                           twoGrp.counts.resolvedBits != 0;
        std::printf(
            "d3d12 multiview gate focus-group mask copy flush: focus differs %d (grouped/per draw focus_wrong %d/%d, "
            "eyes_wrong %d/%d), grouped draws=%llu drawn for a mask copy=%llu errors=%d/%d -> %s\n",
            twoDiff, twoGrp.focusWrong, twoPer.focusWrong, twoGrp.eyesWrong, twoPer.eyesWrong,
            static_cast<unsigned long long>(twoGrp.grouped), static_cast<unsigned long long>(twoGrp.oursFlushes),
            twoGrp.errors, twoPer.errors, twoOk ? "PASS" : "CHECK (see the numbers)");
        std::printf(
            "d3d12 multiview gate focus-group mask copy flush control: the same buffer again, drawn for a mask "
            "copy=%llu -> %s\n",
            static_cast<unsigned long long>(twoSame.oursFlushes),
            twoSame.oursFlushes == 0 ? "FAIL as it must" : "CHECK (drawn without a copy)");
        check(twoOk && twoSame.oursFlushes == 0,
              "focus groups: a mask index copied while a group is open draws the group first, as per draw");
    }
    const double analytic = kMaskEdgePx / kEye, halfFocusPx = 0.5 / 4.0 / kEye;  // (density 4)
    auto good = [&](const MaskRun& m) {
        return m.focusWrong == 0 && m.eyesWrong == 0 && m.errors == 0 && !m.removed &&
               std::fabs(m.edge[0] - analytic) <= halfFocusPx && std::fabs(m.edge[1] - analytic) <= halfFocusPx &&
               m.counts.producerDraws > 0 && m.counts.copies > 0 && m.counts.resolvedBits != 0;
    };
    const bool pass = good(on);
    std::printf(
        "d3d12 multiview gate screen masks: producer_draws=%llu copies=%llu reads=%llu resolved_slots=%016llx "
        "focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f (analytic %.5f, a focus pixel %.5f) debug_errors=%d "
        "-> %s\n",
        static_cast<unsigned long long>(on.counts.producerDraws), static_cast<unsigned long long>(on.counts.copies),
        static_cast<unsigned long long>(on.counts.reads), static_cast<unsigned long long>(on.counts.resolvedBits),
        on.focusWrong, on.pixels, on.eyesWrong, on.edge[0], on.edge[1], analytic, 2 * halfFocusPx, on.errors,
        pass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks control: masks off (the paths of 817bda78), focus_wrong=%d of %u "
        "magnified_wrong=%d edge_world=%.5f,%.5f eyes_wrong=%d -> %s\n",
        off.focusWrong, off.pixels, off.magnifiedWrong, off.edge[0], off.edge[1], off.eyesWrong,
        off.focusWrong > 0 ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
    check(pass,
          "screen masks: the focus views' mask edge at its analytic world position to the focus pixel, both "
          "eyes, from our producer twin's slice 1 through the index's table slot; the eyes untouched");
    check(off.focusWrong > 0 && off.magnifiedWrong == 0 && off.eyesWrong == 0 && off.errors == 0,
          "screen masks: control, the masks off magnify the eye's mask in the focus views (the edge off)");
    const bool msaaPass = good(msaa) && msaa.refused == 0;
    std::printf(
        "d3d12 multiview gate screen masks msaa: the producer's depth made by a compute pass on a list not submitted "
        "yet, refused=%llu producer_draws=%llu focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f debug_errors=%d "
        "-> %s\n",
        static_cast<unsigned long long>(msaa.refused), static_cast<unsigned long long>(msaa.counts.producerDraws),
        msaa.focusWrong, msaa.pixels, msaa.eyesWrong, msaa.edge[0], msaa.edge[1], msaa.errors,
        msaaPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks msaa control: filled only from the producer's list, refused=%llu "
        "focus_wrong=%d magnified_wrong=%d debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(msaaBefore.refused), msaaBefore.focusWrong, msaaBefore.magnifiedWrong,
        msaaBefore.errors, msaaBefore.focusWrong > 0 ? "FAIL as it must" : "CHECK (the control passed)");
    std::printf("     log: %s\n     log: %s\n", log_last("MSAA depth fill in its writer's list").c_str(),
                log_last("NOT filled, the producer refused").c_str());
    check(msaaPass,
          "screen masks: under MSAA the producer's depth gets its focus views in the list that writes it "
          "(ace_msaa_depth_fill_own_list), whatever list "
          "the producer is on; the focus views' mask edge at its analytic position, the eyes untouched");
    check(
        msaaBefore.refused > 0 && msaaBefore.focusWrong > 0 && msaaBefore.magnifiedWrong == 0 && msaaBefore.errors == 0,
        "screen masks: control, under MSAA without it the producer is refused and the eye's mask magnified");
    std::printf(
        "d3d12 multiview gate screen masks other index control: the material's index changed to another (a second "
        "pass, "
        "a mirror), focus_wrong=%d (the eye mask, as off: %d) -> %s\n",
        on.otherIndexWrong, off.focusWrong,
        on.otherIndexWrong == off.focusWrong ? "FAIL as it must" : "CHECK (another index read our slice)");
    check(on.otherIndexWrong == off.focusWrong,
          "screen masks: a draw whose index differs from the value resolved reads the eye mask (the guard per draw)");
    // The GPU profile's P6 (mv12_gpu_profile_mask_phase): the masks off as a refused producer leaves them (the eye
    // mask magnified, as the masks off at the session), not counted as refused; back in P0 the masks right again.
    const bool p6Pass = on.p6Magnified == 0 && on.p6Wrong == off.focusWrong && on.p6Refused == 0 &&
                        on.p6BackWrong == 0 && on.errors == 0;
    std::printf(
        "d3d12 multiview gate screen masks profile P6: focus_wrong=%d (masks off: %d) magnified_wrong=%d refused=%llu; "
        "back in P0 focus_wrong=%d -> %s\n",
        on.p6Wrong, off.focusWrong, on.p6Magnified, static_cast<unsigned long long>(on.p6Refused), on.p6BackWrong,
        p6Pass ? "PASS" : "CHECK (P6 not as the masks off, counted as refused, or P0 not right after it)");
    std::printf(
        "d3d12 multiview gate screen masks profile P6 control: P0's focus views against the eye mask magnified, "
        "magnified_wrong=%d -> %s\n",
        on.magnifiedWrong, on.magnifiedWrong > 0 ? "FAIL as it must" : "CHECK (P0 can't be told from P6)");
    check(p6Pass, "screen masks: the GPU profile's P6 turns the masks off as a refused producer would, P0 after it");
    check(on.magnifiedWrong > 0, "screen masks: control, P0's focus views aren't the eye mask magnified");
    // ACE's path: a stereo material doubled by its twin (focus_pass), a bilinear sampler, frames in flight; then the
    // mask texture let go and made again at the same index, and the lists moved to a heap made later.
    const bool acePass = good(ace) && ace.held && ace.churnWrong == 0;
    std::printf(
        "d3d12 multiview gate screen masks stereo in flight: focus_wrong=%d of %u (bilinear) edge_world=%.5f,%.5f "
        "eyes_wrong=%d; mask texture let go: still held by us=%d; after it was made again and a later heap: "
        "focus_wrong=%d; device_removed=%d debug_errors=%d -> %s\n",
        ace.focusWrong, ace.pixels, ace.edge[0], ace.edge[1], ace.eyesWrong, ace.held ? 1 : 0, ace.churnWrong,
        ace.removed ? 1 : 0, ace.errors, acePass ? "PASS" : "CHECK (see the FAIL lines)");
    check(acePass,
          "screen masks: the stereo material (focus_pass, a bilinear read) right with frames in flight; a mask "
          "texture let go stays held while a table may name it; a texture made again and a heap made later "
          "come right again; no debug error, no device removal");
    // A producer whose depth isn't a room texture: its redraw refused, the focus views the eye mask magnified.
    const bool nrPass = nonRoom.refused > 0 && nonRoom.magnifiedWrong == 0 && nonRoom.errors == 0 && !nonRoom.removed &&
                        nonRoom.counts.resolvedBits == 0;
    std::printf(
        "d3d12 multiview gate screen masks producer refused: its depth not a room, refused=%llu resolved_slots=%016llx "
        "magnified_wrong=%d debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(nonRoom.refused), static_cast<unsigned long long>(nonRoom.counts.resolvedBits),
        nonRoom.magnifiedWrong, nonRoom.errors, nrPass ? "PASS" : "CHECK (see the FAIL lines)");
    check(nrPass,
          "screen masks: a producer reading a non-room texture at the eye-atlas UV is refused; the focus views "
          "keep the eye mask, no slot resolved");
    // ACE's shadow mask: drawn at half resolution (never a room), the hi-Z read through the same register by another
    // pipeline in turn. Its focus views from our texture at full focus density; the hi-Z reader untouched.
    MaskCase half;
    half.halfRes = true;
    half.p6 = true;
    const MaskRun halfOn = screen_mask_run(r, errors, half);
    half.on = false;
    half.p6 = false;
    const MaskRun halfOff = screen_mask_run(r, errors, half);
    const bool halfPass = good(halfOn) && halfOn.hizWrong == 0 && halfOn.hizPixels > 0;
    std::printf(
        "d3d12 multiview gate screen masks half resolution: mask %ux%u (not a room), producer_draws=%llu "
        "resolved_slots=%016llx focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f (analytic %.5f, a focus "
        "pixel %.5f) hiz_reader_wrong=%d of %u debug_errors=%d -> %s\n",
        kAtlasW / 2, kEye / 2, static_cast<unsigned long long>(halfOn.counts.producerDraws),
        static_cast<unsigned long long>(halfOn.counts.resolvedBits), halfOn.focusWrong, halfOn.pixels, halfOn.eyesWrong,
        halfOn.edge[0], halfOn.edge[1], analytic, 2 * halfFocusPx, halfOn.hizWrong, halfOn.hizPixels, halfOn.errors,
        halfPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks half resolution control: masks off, focus_wrong=%d of %u "
        "edge_world=%.5f,%.5f eyes_wrong=%d -> %s\n",
        halfOff.focusWrong, halfOff.pixels, halfOff.edge[0], halfOff.edge[1], halfOff.eyesWrong,
        halfOff.focusWrong > 0 ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
    check(halfPass,
          "screen masks: a half-resolution mask (not a room): its focus views drawn into our texture at focus "
          "resolution, the edge at its analytic world position in both eyes; another pipeline reading the hi-Z "
          "through the same register keeps the game's texture");
    check(halfOff.focusWrong > 0 && halfOff.eyesWrong == 0 && halfOff.errors == 0,
          "screen masks: control, the half-resolution mask off magnifies the eye's mask in the focus views");
    // ... and P6 on the half-resolution mask (our texture's producer not drawn): its focus views as the masks off.
    const bool halfP6 = halfOn.p6Wrong == halfOff.focusWrong && halfOn.p6Refused == 0 && halfOn.p6BackWrong == 0;
    std::printf(
        "d3d12 multiview gate screen masks half resolution profile P6: focus_wrong=%d (masks off: %d) "
        "magnified_wrong=%d refused=%llu; back in P0 focus_wrong=%d -> %s\n",
        halfOn.p6Wrong, halfOff.focusWrong, halfOn.p6Magnified, static_cast<unsigned long long>(halfOn.p6Refused),
        halfOn.p6BackWrong, halfP6 ? "PASS" : "CHECK (P6 not as the masks off, or P0 not right after it)");
    check(halfP6, "screen masks: P6 on a mask that isn't a room as the masks off, P0 right after it");
    // The hi-Z reader always first, one root signature for both: each buffer's index is copied, so the materials'
    // value is read back too (the copy taken once per list and root signature never read it).
    MaskCase first;
    first.halfRes = first.hizFirst = true;
    const MaskRun hizFirst = screen_mask_run(r, errors, first);
    const bool firstPass = good(hizFirst) && hizFirst.hizWrong == 0;
    std::printf(
        "d3d12 multiview gate screen masks hi-Z first: one root signature, the hi-Z reader before the materials every "
        "frame, resolved_slots=%016llx focus_wrong=%d of %u hiz_reader_wrong=%d copies=%llu debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(hizFirst.counts.resolvedBits), hizFirst.focusWrong, hizFirst.pixels,
        hizFirst.hizWrong, static_cast<unsigned long long>(hizFirst.counts.copies), hizFirst.errors,
        firstPass ? "PASS" : "CHECK (see the FAIL lines)");
    check(firstPass,
          "screen masks: the materials' index is read back though another pipeline reading the same register "
          "through the same root signature draws first in every list");
    // ACE's producer also reads normals that aren't a room: they're read at the eye's resolution, the depth (a room)
    // from slice 1; the mask at half resolution (a texture of ours) and at the atlas's (a room, its slice 1).
    for (const bool halfRes : {true, false}) {
        MaskCase nc;
        nc.normals = true;
        nc.halfRes = halfRes;
        const MaskRun nm = screen_mask_run(r, errors, nc);
        const bool nPass = good(nm) && nm.refused == 0;
        std::printf(
            "d3d12 multiview gate screen masks normals not a room (%s mask): refused=%llu resolved_slots=%016llx "
            "focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f debug_errors=%d -> %s\n",
            halfRes ? "half-resolution" : "room", static_cast<unsigned long long>(nm.refused),
            static_cast<unsigned long long>(nm.counts.resolvedBits), nm.focusWrong, nm.pixels, nm.eyesWrong, nm.edge[0],
            nm.edge[1], nm.errors, nPass ? "PASS" : "CHECK (see the FAIL lines)");
        check(nPass, halfRes ? "screen masks: a producer reading a non-room input at the eye-atlas UV draws the "
                               "half-resolution mask's focus views (that input at the eye's resolution)"
                             : "screen masks: a producer reading a non-room input at the eye-atlas UV draws the room "
                               "mask's slice 1 (that input at the eye's resolution)");
    }
    // A pass of the producer's shape into another plain target with a depth bound: never named by a reader, so never
    // drawn for, refused or able to suspend the real mask.
    MaskCase dec;
    dec.halfRes = dec.decoy = true;
    const MaskRun decoy = screen_mask_run(r, errors, dec);
    const bool decoyPass = good(decoy) && decoy.refused == 0;
    std::printf(
        "d3d12 multiview gate screen masks decoy: a producer-shaped pass into an unread target with a depth bound, "
        "refused=%llu resolved_slots=%016llx focus_wrong=%d of %u debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(decoy.refused), static_cast<unsigned long long>(decoy.counts.resolvedBits),
        decoy.focusWrong, decoy.pixels, decoy.errors, decoyPass ? "PASS" : "CHECK (see the FAIL lines)");
    check(decoyPass,
          "screen masks: a producer-shaped pass into a target no reader names is left alone; the real mask still "
          "resolves");
    // ACE's rain race: focus culling's split (the material drawn by its focus-flag twin), then the producer no longer
    // drawn: no slot resolved. The split draw's focus views read the eye masks (identity reads, the eye mask
    // magnified) with no blocker, the focus views still shown. Control: the old way, such a draw a blocker.
    MaskCase sp;
    sp.stereo = true;
    sp.split = 2;
    sp.producerStops = true;
    sp.writers = true;
    const int clears0 = log_count_here("by a render target clear"), draws0 = log_count_here("by a draw into it");
    const MaskRun stop = screen_mask_run(r, errors, sp);
    const int clearLines = log_count_here("by a render target clear") - clears0,
              drawLines = log_count_here("by a draw into it") - draws0;
    sp.writers = false;
    sp.masksBlock = true;
    const int clearsOld0 = log_count_here("by a render target clear");
    const int mixedBefore = log_count_here("in a doubling list drawn by the game's pipeline"),
              mixedMaskBefore =
                  log_count_here("drawn by the game's pipeline (a split draw without its focus constants");
    const MaskRun stopOld = screen_mask_run(r, errors, sp);
    // The blocker's reason said in its run (a budget per reason, not per session), and the split's per-second line
    // naming its causes. Control: those lines read with the old label, every draw left to the eyes "no flag twin":
    // a line whose draws were left for the mask table (the old label misnames them).
    const int mixedMask =
        log_count_here("drawn by the game's pipeline (a split draw without its focus constants") - mixedMaskBefore;
    const std::string splitLine = log_last("focus cull split on: last second");
    const bool labels = splitLine.find("focus-flag twin not ready") != std::string::npos &&
                        splitLine.find("no slot resolved") != std::string::npos &&
                        splitLine.find("(no flag twin)") == std::string::npos;
    const int maskLeftLines = log_count_here("focus cull split on: last second") -
                              log_count_here("left to the eyes (0 focus-flag twin not ready, 0 no mask table bound)");
    const bool causePass = mixedMask > 0 && labels;
    std::printf(
        "d3d12 multiview gate blocker reasons: the mask table reason said %d time(s) in its run (mixed lines of "
        "every reason before it on this thread: %d); the split line by cause=%d -> %s\n",
        mixedMask, mixedBefore, labels ? 1 : 0, causePass ? "PASS" : "CHECK (a reason hidden, or the old label)");
    std::printf("     log: %s\n", splitLine.c_str());
    std::printf(
        "d3d12 multiview gate blocker reasons control: the old label (\"no flag twin\") on %d split line(s) whose "
        "draws were left to the eyes for a cause -> %s\n",
        maskLeftLines, maskLeftLines > 0 ? "FAIL as it must (misnamed)" : "CHECK (no draw left: can't tell)");
    check(causePass,
          "doubling: each blocker reason said within its own budget; the split line names its causes (flag twin, "
          "mask table, with the eye masks by why)");
    // ace_multiview_mask_writers: the resolved mask's other writer (the frame's clear before its producer) named, the
    // producer's own draws never; the slot's loss said with why. Control: the key off, no writer named.
    const int clearsOld = log_count_here("by a render target clear") - clearsOld0;
    const int lostLines = log_count_here("no longer resolved at frame");
    const bool writersPass = clearLines > 0 && drawLines == 0 && lostLines > 0;
    std::printf(
        "d3d12 multiview gate screen masks writers: a render target clear named %d line(s), the producer's draws %d; "
        "slot lost lines %d -> %s\n",
        clearLines, drawLines, lostLines, writersPass ? "PASS" : "CHECK (see the counts)");
    std::printf("     log: %s\n     log: %s\n", log_last("screen masks: writer: slot").c_str(),
                log_last("no longer resolved at frame").c_str());
    std::printf("d3d12 multiview gate screen masks writers control: the key off, lines=%d -> %s\n", clearsOld,
                clearsOld == 0 ? "FAIL as it must (no writer named)" : "CHECK (named with the key off)");
    check(writersPass && clearsOld == 0,
          "screen masks: a resolved mask's writer other than its producer named (the key on only), its producer "
          "never; a slot that stops being resolved said with why");
    const bool stopPass = good(stop) && stop.stopBits == 0 && stop.stopMagnified == 0 && stop.stopBlockers == 0 &&
                          stop.stopEyeMasks > 0 && stop.splitDraws > 0 && stop.stopReady;
    std::printf(
        "d3d12 multiview gate screen masks split no slot: resolved before=%016llx focus_wrong=%d; producer stopped: "
        "resolved=%016llx split_draws=%llu with_eye_masks=%llu blockers=%llu magnified_wrong=%d of %u shown=%d "
        "debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(stop.counts.resolvedBits), stop.focusWrong,
        static_cast<unsigned long long>(stop.stopBits), static_cast<unsigned long long>(stop.splitDraws),
        static_cast<unsigned long long>(stop.stopEyeMasks), static_cast<unsigned long long>(stop.stopBlockers),
        stop.stopMagnified, stop.pixels, stop.stopReady ? 1 : 0, stop.errors,
        stopPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks split no slot control: such a draw a blocker (the old way), blockers=%llu "
        "magnified_wrong=%d shown=%d -> %s\n",
        static_cast<unsigned long long>(stopOld.stopBlockers), stopOld.stopMagnified, stopOld.stopReady ? 1 : 0,
        stopOld.stopBlockers > 0 && stopOld.stopMagnified > 0 ? "FAIL as it must" : "CHECK (the old way drew them)");
    std::printf("     log: %s\n", log_last("with no mask slot of ours to read here").c_str());
    check(stopPass,
          "screen masks: a split draw with no mask slot resolved draws its focus views reading the eye masks, no "
          "blocker, the focus views kept");
    if (stopOld.errors) std::printf("     note: the old way's run had %d debug error(s) (above)\n", stopOld.errors);
    check(stopOld.stopBlockers > 0 && stopOld.stopMagnified > 0,
          "screen masks: control, the old blocker leaves the focus views out");
    const uint64_t wantPost = static_cast<uint64_t>(at.postPasses) * aceTail.postFrames;
    // (this fixture has no final pass, so its image source is held whatever the tail: the hold for want of tail slots
    // is what ring_full counts, the reason the log names in the control)
    const bool tailPass = aceTail.tables && aceTail.postDoubled >= wantPost && aceTail.postRingFull == 0 &&
                          aceTail.focusWrong == 0 && aceTail.errors == 0 && aceTail.counts.resolvedBits != 0;
    std::printf(
        "d3d12 multiview gate screen masks ace tail: tail=576 tables=%d post_doubled=%llu of %llu ring_full=%llu "
        "held_no_final_pass=%llu focus_wrong=%d debug_errors=%d -> %s\n",
        aceTail.tables ? 1 : 0, static_cast<unsigned long long>(aceTail.postDoubled),
        static_cast<unsigned long long>(wantPost), static_cast<unsigned long long>(aceTail.postRingFull),
        static_cast<unsigned long long>(aceTail.postHeld), aceTail.focusWrong, aceTail.errors,
        tailPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf("d3d12 multiview gate screen masks ace tail control: tail=128, ring_full=%llu -> %s\n",
                static_cast<unsigned long long>(smallTail.postRingFull),
                smallTail.postRingFull > 0 ? "FAIL as it must (the load needs the tail's share)" : "CHECK");
    check(tailPass,
          "screen masks: with ACE's 576-slot tail our tables leave the post stage its share: 40 post passes a "
          "frame in flight all doubled, none left for want of tail slots, the masks right");
    check(smallTail.postRingFull > 0 && smallTail.errors == 0,
          "screen masks: control, a 128-slot tail can't carry the post load (so the share above is what carries it)");
}

}  // namespace mv12test
