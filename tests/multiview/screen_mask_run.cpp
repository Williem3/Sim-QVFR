// Focus screen masks on ACE's chain-off frame through the real hooks on WARP.
#include "multiview/screen_mask_run.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

namespace {

// The multisampled depth of MaskCase::msaa, on a list of its own: a per-eye depth-only scene pass (the depth the
// single-sample case draws, out of SV_Depth), then sample 0 written into the producer's depth by a compute pass.
struct MsaaDepth {
    static constexpr UINT kViews = 200, kSamples = 4;  // (its two views in the bound heap; every adapter has 4 samples)
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12DescriptorHeap> dsvs;
    ComPtr<ID3D12RootSignature> graphicsRoot, computeRoot;
    ComPtr<ID3D12PipelineState> draw, resolve;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;

    bool make(Run& r, ID3D12RootSignature* depthRoot, const std::vector<uint8_t>& quadVs, ID3D12Resource* single) {
        constexpr char kDepthPs[] = R"(
cbuffer E : register(b0) { float4 eye; };
float main(float4 pos : SV_Position) : SV_Depth {
    const float x = pos.x >= eye.x ? pos.x - eye.x : pos.x;
    return 0.5 + 0.5 * (x / eye.x * 2 - 1);
})";
        constexpr char kResolveCs[] = R"(
Texture2DMS<float> ms : register(t0);
RWTexture2D<float> o : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { o[id.xy] = ms.Load(int2(id.xy), 0); }
)";
        std::string err;
        const auto ps = dxil::compile_hlsl(kDepthPs, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        const auto cs = dxil::compile_hlsl(kResolveCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        graphicsRoot = depthRoot;
        const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                                  {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER table{};
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable = {2, ranges};
        const auto blob = serialize({1, &table, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        r.device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&computeRoot));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC g{};
        g.pRootSignature = depthRoot;
        g.VS = {quadVs.data(), quadVs.size()};
        g.PS = {ps.data(), ps.size()};
        g.SampleMask = UINT_MAX;
        g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        g.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        g.RasterizerState.DepthClipEnable = TRUE;
        g.DepthStencilState.DepthEnable = TRUE;
        g.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        g.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        g.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        g.SampleDesc.Count = kSamples;
        r.device->CreateGraphicsPipelineState(&g, IID_PPV_ARGS(&draw));
        D3D12_COMPUTE_PIPELINE_STATE_DESC c{};
        c.pRootSignature = computeRoot.Get();
        c.CS = {cs.data(), cs.size()};
        r.device->CreateComputePipelineState(&c, IID_PPV_ARGS(&resolve));
        const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = single->GetDesc();
        d.DepthOrArraySize = 1;  // (as the game asks: ours adds the slice)
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.SampleDesc.Count = kSamples;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_D32_FLOAT;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                          IID_PPV_ARGS(&depth));
        const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        r.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&dsvs));
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        if (!draw || !resolve || !depth || !dsvs || !alloc) return false;
        D3D12_DEPTH_STENCIL_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_D32_FLOAT;
        v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        r.device->CreateDepthStencilView(depth.Get(), &v, dsvs->GetCPUDescriptorHandleForHeapStart());
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
        return list && SUCCEEDED(list->Close());
    }
    void views(Run& r, ID3D12DescriptorHeap* heap, UINT inc, ID3D12Resource* single) {
        D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
        at.ptr += SIZE_T{kViews} * inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = DXGI_FORMAT_R32_FLOAT;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        r.device->CreateShaderResourceView(depth.Get(), &s, at);
        at.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        r.device->CreateUnorderedAccessView(single, nullptr, &u, at);
    }
    // One frame's list, closed and not submitted. `single` comes as a render target and is left for the producer.
    void record(ID3D12DescriptorHeap* heap, UINT inc, ID3D12Resource* single) {
        alloc->Reset();
        ID3D12GraphicsCommandList* l = list.Get();
        l->Reset(alloc.Get(), nullptr);
        l->SetDescriptorHeaps(1, &heap);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
        l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->SetPipelineState(draw.Get());
        l->SetGraphicsRootSignature(graphicsRoot.Get());
        const float eyeW[4] = {float(kEye), 0, 0, 0};
        l->SetGraphicsRoot32BitConstants(0, 4, eyeW, 0);
        l->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        for (UINT e = 0; e < 2; ++e) {
            const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
            const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
            l->RSSetViewports(1, &v);
            l->RSSetScissorRects(1, &sc);
            l->DrawInstanced(12, 1, 0, 0);  // (12 vertices: a scene draw)
        }
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        b[1].Transition = {single, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        l->ResourceBarrier(2, b);
        l->SetPipelineState(resolve.Get());
        l->SetComputeRootSignature(computeRoot.Get());
        D3D12_GPU_DESCRIPTOR_HANDLE table = heap->GetGPUDescriptorHandleForHeapStart();
        table.ptr += UINT64{kViews} * inc;
        l->SetComputeRootDescriptorTable(0, table);
        l->Dispatch((kAtlasW + 7) / 8, (kEye + 7) / 8, 1);
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        l->ResourceBarrier(2, b);
        l->Close();
    }
};

}  // namespace

// ---- focus screen masks on ACE's chain-off frame (WARP, real hooks, the debug layer) ----
// Each frame: a per-eye depth pass (a scene draw: 12 vertices) writing 0.5 + 0.5 x the eye's NDC x; a deferred-shadows
// shaped producer (a per-eye full-screen pass: TEXCOORD x k + c reads that depth, the world position rebuilt with an
// inverse block from (2 tc - 1, -(2 tc - 1), depth, 1); its mask 1 where world x < kMaskEdge); a per-eye material
// reading the mask at SV_Position / screen through a bindless index in its frame constants (at register 5.y, the
// screen at 3: nothing of ACE's layout). World x is the eye-local pixel / 64, so the edge sits at eye pixel 34.5: the
// middle of an eye texel, where the eye's mask (point-sampled) puts it at 34.0, two focus pixels off at density 4.
// Asserted on pixels: every focus pixel's mask is the analytic one at its own eye position, both eyes; the eyes as the
// eye pass draws them. `on` false: the same frame with the masks off (the paths of 817bda78): the control.
MaskRun screen_mask_run(Run& r, const std::function<int(const char*)>& errors, const MaskCase& mc) {
    MaskRun out;
    mv::set_post_chain(false);
    mv::set_focus_aa_for_tests(false, 0);
    mv::set_stages(mv::kStagePost | mv::kStagePerEye, false);
    mv::set_screen_masks(mc.on);
    mv::set_mask_writers(mc.writers);
    mv::set_tail_wanted(mc.tail);
    mv::set_msaa_depth_fill_own_list(mc.msaa && mc.fillOwnList);
    mv::set_focus_textures(mc.focusTextures);
    mv::focus_textures_settle_ms(0);
    mv::focus_textures_scale_off(mc.scaleOff);
    mv::set_focus_group(!mc.ungrouped);
    const mv::FocusGroupCounts grp0 = mv::focus_group_counts();
    const uint64_t refused0 = mv::screen_mask_counts().producerRefused;
    std::string err;
    constexpr char kQuadVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    return float4(p.x * 2 - 1, 1 - p.y * 2, 0.5, 1);
})";
    constexpr char kStereoQuadVs[] = R"(
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
O main(uint id : SV_VertexID, uint inst : SV_InstanceID) {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    O o;
    o.pos = float4(p.x * 2 - 1, 1 - p.y * 2, 0.5, 1);
    o.vp = inst & 1;
    return o;
})";
    constexpr char kDepthPs[] = R"(
cbuffer E : register(b0) { float4 eye; };
float main(float4 pos : SV_Position) : SV_Target {
    const float x = pos.x >= eye.x ? pos.x - eye.x : pos.x;
    return 0.5 + 0.5 * (x / eye.x * 2 - 1);
})";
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
    const float4 ndc = float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1);
    const float4 w = mul(inverseViewProjection, ndc);
    const float3 world = w.xyz / w.w;
    return float2(world.x < edge.x ? 1 : 0, world.y);
})";
    constexpr char kShadowNormalsPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
Texture2D<float> normalTex : register(t1);
SamplerState samPoint : register(s0);
float2 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float n = normalTex.SampleLevel(samPoint, uv, 0);
    const float4 ndc = float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1);
    const float4 w = mul(inverseViewProjection, ndc);
    const float3 world = w.xyz / w.w;
    return float2(world.x < edge.x ? 1 : 0, world.y + n);
})";
    constexpr char kMaterialPs[] = R"(
cbuffer Frame : register(b0) { float4 pad0[3]; float4 screen; float4 pad1; uint4 idx; };
Texture2D<float4> bindless[] : register(t0, space1);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position) : SV_Target {
    const float m = bindless[NonUniformResourceIndex(idx.y)].SampleLevel(s, pos.xy / screen.xy, 0).x;
    return float4(m, 0, 0, 1);
})";
    const std::vector<std::wstring> vsArgs{L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"},
        psArgs{L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto quadVs = dxil::compile_hlsl(kQuadVs, vsArgs, &err),
               stereoVs = dxil::compile_hlsl(kStereoQuadVs, vsArgs, &err),
               depthPs = dxil::compile_hlsl(kDepthPs, psArgs, &err), triVs = dxil::compile_hlsl(kTriVs, vsArgs, &err),
               shadowPs = dxil::compile_hlsl(mc.normals ? kShadowNormalsPs : kShadowPs, psArgs, &err),
               matPs = dxil::compile_hlsl(kMaterialPs, psArgs, &err);
    D3D12_STATIC_SAMPLER_DESC point{};
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    point.MaxLOD = D3D12_FLOAT32_MAX;
    point.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC matSampler = point;
    if (mc.linear) matSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;  // (ACE's: a bilinear read of the mask)
    D3D12_ROOT_PARAMETER dp{};
    dp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    dp.Constants = {0, 0, 4};
    const auto dBlob = serialize({1, &dp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const D3D12_DESCRIPTOR_RANGE depthRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, mc.normals ? 2u : 1u, 0, 0, 0};
    const D3D12_DESCRIPTOR_RANGE bindlessRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0};
    D3D12_ROOT_PARAMETER pp[2] = {};
    pp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    pp[0].Descriptor = {0, 0};
    pp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    pp[1].DescriptorTable = {1, &depthRange};
    pp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto pBlob = serialize({2, pp, 1, &point, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_ROOT_PARAMETER mp[2] = {pp[0], pp[1]};
    mp[1].DescriptorTable = {1, &bindlessRange};
    const auto mBlob = serialize({2, mp, 1, &matSampler, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> depthRoot, prodRoot, matRoot;
    r.device->CreateRootSignature(0, dBlob.data(), dBlob.size(), IID_PPV_ARGS(&depthRoot));
    r.device->CreateRootSignature(0, pBlob.data(), pBlob.size(), IID_PPV_ARGS(&prodRoot));
    r.device->CreateRootSignature(0, mBlob.data(), mBlob.size(), IID_PPV_ARGS(&matRoot));
    ComPtr<ID3D12CommandSignature> matSig;  // (indirect: a root CBV, then DRAW)
    {
        D3D12_INDIRECT_ARGUMENT_DESC ma[2] = {};
        ma[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
        ma[0].ConstantBufferView.RootParameterIndex = 0;
        ma[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_COMMAND_SIGNATURE_DESC msd{24, 2, ma, 0};
        r.device->CreateCommandSignature(&msd, matRoot.Get(), IID_PPV_ARGS(&matSig));
    }
    auto pso = [&](ID3D12RootSignature* root, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps,
                   DXGI_FORMAT f, DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root;
        d.VS = {vs.data(), vs.size()};
        d.PS = {ps.data(), ps.size()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = f;
        d.DSVFormat = depth;  // (depth test off: bound only)
        d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> p;
        r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
        return p;
    };
    if (mc.split) {  // (before the material's pipeline: its focus-flag twin made with its twin)
        mv::FocusCullTest t;
        t.masksBlock = mc.masksBlock;
        mv::set_focus_cull(mc.split, 0, t);
    }
    const uint64_t twins0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused);
    const ComPtr<ID3D12PipelineState> depthPso = pso(depthRoot.Get(), quadVs, depthPs, DXGI_FORMAT_R32_FLOAT),
                                      prodPso = pso(prodRoot.Get(), triVs, shadowPs, DXGI_FORMAT_R32G32_FLOAT),
                                      matPso = pso(matRoot.Get(), mc.stereo ? stereoVs : quadVs, matPs,
                                                   DXGI_FORMAT_R32G32B32A32_FLOAT),
                                      hizPso = pso(matRoot.Get(), quadVs, matPs, DXGI_FORMAT_R32G32B32A32_FLOAT),
                                      decoyPso = pso(prodRoot.Get(), triVs, shadowPs, DXGI_FORMAT_R32G32_FLOAT,
                                                     DXGI_FORMAT_D32_FLOAT);
    if (mc.stereo) {  // (the stereo twin made from its creation on)
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    if (mc.dump) mv::live_eyes_for_tests(true);  // (the game's buffers seen made, as in a game started with it on)
    ComPtr<ID3D12Resource> depthRoom, maskRoom, colourRoom, cb, plainDepth;
    if (mc.msaa) {  // (written by a compute pass, with mips as ACE's)
        td.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        td.MipLevels = 2;
    }
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&depthRoom));
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    td.MipLevels = 1;
    MsaaDepth msaaDepth;
    if (mc.msaa && !msaaDepth.make(r, depthRoot.Get(), quadVs, depthRoom.Get())) {
        check(false, "screen masks msaa: the test's pipelines and depth");
        mv::set_screen_masks(false);
        return out;
    }
    D3D12_RESOURCE_DESC maskDesc = td;
    maskDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
    if (mc.halfRes) {  // (half the atlas each way: not a room)
        maskDesc.Width = kAtlasW / 2;
        maskDesc.Height = kEye / 2;
    }
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &maskDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      nullptr, IID_PPV_ARGS(&maskRoom));
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colourRoom));
    ComPtr<ID3D12Resource> hizOut, decoyOut, decoyDepth;  // (halfRes: the hi-Z reader's output; the decoy's targets)
    {
        D3D12_RESOURCE_DESC dd = maskDesc;  // (the mask's size and format: a plain target, never named by a reader)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&decoyOut));
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                          IID_PPV_ARGS(&decoyDepth));
    }
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&hizOut));
    D3D12_RESOURCE_DESC pd2 = td;  // (not the atlas size: never a room)
    pd2.Format = DXGI_FORMAT_R32_FLOAT;
    pd2.Width = kAtlasW + 2;
    pd2.Flags = D3D12_RESOURCE_FLAG_NONE;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pd2, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                      nullptr, IID_PPV_ARGS(&plainDepth));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 2048, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    ComPtr<ID3D12Resource> matArgs;  // (indirect: the material's two commands, its CBV and DRAW 12 x 2)
    if (mc.indirect) {
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&matArgs));
        uint8_t* a8 = nullptr;
        matArgs->Map(0, nullptr, reinterpret_cast<void**>(&a8));
        const UINT64 va = cb->GetGPUVirtualAddress() + 512;
        const D3D12_DRAW_ARGUMENTS da{12, 2, 0, 0};
        for (int c = 0; c < 2; ++c) {
            std::memcpy(a8 + 24 * c, &va, 8);
            std::memcpy(a8 + 24 * c + 8, &da, 16);
        }
        matArgs->Unmap(0, nullptr);
    }
    constexpr UINT kMaskIndex = 2000, kDepthSlot = 100, kHizIndex = 2500;
    uint32_t* cbWords = nullptr;
    cb->Map(0, nullptr, reinterpret_cast<void**>(&cbWords));
    {
        float* c = reinterpret_cast<float*>(cbWords);
        for (int e = 0; e < 2; ++e) {  // the producer's params per eye (column-major: register r + j column j)
            float* p = c + e * 64;
            std::memset(p, 0, 256);
            p[2 * 4 + 0] = 1;  // world.x = depth
            p[1 * 4 + 1] = 1;  // world.y = ndc y
            p[3 * 4 + 3] = 1;  // w = 1
            p[16] = 0.5f, p[17] = 1, p[18] = 0.5f * e, p[19] = 0;
            p[20] = static_cast<float>(kMaskEdgePx / kEye);
        }
        float* f = c + 128;  // the material's frame constants: screen at register 3, the index at 5.y
        std::memset(f, 0, 256);
        f[12] = float(kAtlasW), f[13] = float(kEye);
        const uint32_t idx[4] = {7, kMaskIndex, 9, 11};
        std::memcpy(f + 20, idx, sizeof(idx));
        float* hz = c + 192;  // the hi-Z reader's: the same layout, its index naming the depth room
        std::memcpy(hz, f, 256);
        const uint32_t hidx[4] = {7, kHizIndex, 9, 11};
        std::memcpy(hz + 20, hidx, sizeof(hidx));
        std::memcpy(c + 256, f, 256);  // (twoBuffers: the material's constants again, at 1024)
    }
    ComPtr<ID3D12DescriptorHeap> big, rtvs;
    D3D12_DESCRIPTOR_HEAP_DESC bigDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 70000,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&big));
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 6};
    r.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    ComPtr<ID3D12DescriptorHeap> dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC dsd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    r.device->CreateDescriptorHeap(&dsd, IID_PPV_ARGS(&dsvs));
    const D3D12_CPU_DESCRIPTOR_HANDLE decoyDsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateDepthStencilView(decoyDepth.Get(), nullptr, decoyDsv);
    // The post load (postPasses): a post room read through a table of 4 views of the colour room, doubled on slice 1.
    ComPtr<ID3D12Resource> postRoom;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&postRoom));
    D3D12_CPU_DESCRIPTOR_HANDLE postRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    postRtv.ptr += SIZE_T{3} * r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    r.device->CreateRenderTargetView(postRoom.Get(), nullptr, postRtv);
    constexpr char kPostPs[] = R"(
Texture2D<float4> a : register(t0); Texture2D<float4> b : register(t1);
Texture2D<float4> c : register(t2); Texture2D<float4> d : register(t3);
float4 main(float4 pos : SV_Position) : SV_Target {
    const int3 p = int3(pos.xy, 0);
    return a.Load(p) + b.Load(p) * 0.5 + c.Load(p) * 0.25 + d.Load(p) * 0.125;
})";
    const auto postPs = dxil::compile_hlsl(kPostPs, psArgs, &err);
    const D3D12_DESCRIPTOR_RANGE postRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
    D3D12_ROOT_PARAMETER pr{};
    pr.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    pr.DescriptorTable = {1, &postRange};
    pr.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto prBlob = serialize({1, &pr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> postRoot;
    r.device->CreateRootSignature(0, prBlob.data(), prBlob.size(), IID_PPV_ARGS(&postRoot));
    const ComPtr<ID3D12PipelineState> postPso = pso(postRoot.Get(), triVs, postPs, DXGI_FORMAT_R32G32B32A32_FLOAT);
    bool postOn = false;
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               rinc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rt[3], hizRtv{}, decoyRtv{};
    auto views = [&](ID3D12DescriptorHeap* h) {  // the game's views (in `h`) and render targets
        auto cpuAt = [&](UINT i) {
            D3D12_CPU_DESCRIPTOR_HANDLE c = h->GetCPUDescriptorHandleForHeapStart();
            c.ptr += SIZE_T{i} * inc;
            return c;
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        r.device->CreateShaderResourceView(mc.nonRoomDepth ? plainDepth.Get() : depthRoom.Get(), &sv,
                                           cpuAt(kDepthSlot));
        r.device->CreateShaderResourceView(depthRoom.Get(), &sv, cpuAt(kHizIndex));
        r.device->CreateShaderResourceView(plainDepth.Get(), &sv, cpuAt(kDepthSlot + 1));  // (normals: not a room)
        if (mc.msaa) msaaDepth.views(r, h, inc, depthRoom.Get());
        sv.Format = DXGI_FORMAT_R32G32_FLOAT;
        r.device->CreateShaderResourceView(maskRoom.Get(), &sv, cpuAt(kMaskIndex));
        r.device->CreateShaderResourceView(maskRoom.Get(), &sv, cpuAt(kMaskIndex + 1));  // (another pass's index)
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        for (UINT i = 0; i < 4; ++i) r.device->CreateShaderResourceView(colourRoom.Get(), &sv, cpuAt(3000 + i));
        ID3D12Resource* const targets[3] = {depthRoom.Get(), maskRoom.Get(), colourRoom.Get()};
        for (UINT i = 0; i < 3; ++i) {
            rt[i] = rtvs->GetCPUDescriptorHandleForHeapStart();
            rt[i].ptr += SIZE_T{i} * rinc;
            r.device->CreateRenderTargetView(targets[i], nullptr, rt[i]);
        }
        hizRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        hizRtv.ptr += SIZE_T{4} * rinc;
        r.device->CreateRenderTargetView(hizOut.Get(), nullptr, hizRtv);
        decoyRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        decoyRtv.ptr += SIZE_T{5} * rinc;
        r.device->CreateRenderTargetView(decoyOut.Get(), nullptr, decoyRtv);
    };
    views(big.Get());
    out.tables = mc.on && mv::heap_tail(big.Get()) > 0;
    ID3D12DescriptorHeap* heapNow = big.Get();
    // Frames in flight: three allocators and lists, each waited for only when used again.
    ComPtr<ID3D12CommandAllocator> alloc[3];
    ComPtr<ID3D12GraphicsCommandList> lists[3];
    uint64_t done[3] = {};
    for (int i = 0; i < 3; ++i) {
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i]));
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[i].Get(), nullptr,
                                    IID_PPV_ARGS(&lists[i]));
        lists[i]->Close();
    }
    if (mc.msaa) mv::set_msaa_depth_room_for_tests(msaaDepth.depth.Get());
    int frameNo = 0;
    bool producerOn = true;  // (producerStops: off, the mask neither drawn nor cleared)
    auto record = [&]() {
        const int k = mc.inFlight ? frameNo % 3 : 0;
        ++frameNo;
        if (done[k] && r.fence->GetCompletedValue() < done[k]) {
            const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            r.fence->SetEventOnCompletion(done[k], ev);
            WaitForSingleObject(ev, INFINITE);
            CloseHandle(ev);
        }
        if (mc.msaa)
            msaaDepth.record(heapNow, inc, depthRoom.Get());  // (closed here, submitted with the frame's below)
        ID3D12GraphicsCommandList* l = lists[k].Get();
        alloc[k]->Reset();
        l->Reset(alloc[k].Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heapNow};
        l->SetDescriptorHeaps(1, hs);
        auto gpuAt = [&](UINT i) {
            D3D12_GPU_DESCRIPTOR_HANDLE h = heapNow->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64{i} * inc;
            return h;
        };
        const float clear[4] = {-1, -1, -1, -1};
        for (const auto& h : rt)
            if ((producerOn || h.ptr != rt[1].ptr) && !(mc.msaa && h.ptr == rt[0].ptr))
                l->ClearRenderTargetView(h, clear, 0, nullptr);
        if (mc.halfRes) l->ClearRenderTargetView(hizRtv, clear, 0, nullptr);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        auto eyes = [&](auto draw) {
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                l->RSSetViewports(1, &v);
                l->RSSetScissorRects(1, &sc);
                draw(e);
            }
        };
        if (!mc.msaa) {
            l->SetPipelineState(depthPso.Get());
            l->SetGraphicsRootSignature(depthRoot.Get());
            const float eyeW[4] = {float(kEye), 0, 0, 0};
            l->SetGraphicsRoot32BitConstants(0, 4, eyeW, 0);
            l->OMSetRenderTargets(1, &rt[0], FALSE, nullptr);
            eyes([&](int) { l->DrawInstanced(12, 1, 0, 0); });  // (12 vertices: a scene draw)
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {depthRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        if (!mc.msaa) l->ResourceBarrier(1, &b);
        if (mc.dump) {  // (as ACE's normals: made in this list, then made shader-readable for the producer)
            D3D12_RESOURCE_BARRIER nb[2] = {};
            nb[0].Transition = {plainDepth.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                D3D12_RESOURCE_STATE_COPY_SOURCE};
            nb[1].Transition = {plainDepth.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(2, nb);
        }
        l->SetPipelineState(prodPso.Get());
        l->SetGraphicsRootSignature(prodRoot.Get());
        l->SetGraphicsRootDescriptorTable(1, gpuAt(kDepthSlot));
        l->OMSetRenderTargets(1, &rt[1], FALSE, nullptr);
        // (the producer: full screen over one eye of its target, at its scale)
        for (int e = 0; e < 2 && producerOn; ++e) {
            const float at = mc.halfRes ? 0.5f : 1.0f;
            const D3D12_VIEWPORT v{e * kEye * at, 0, kEye * at, kEye * at, 0, 1};
            const D3D12_RECT sc{LONG(e * kEye * at), 0, LONG((e + 1) * kEye * at), LONG(kEye * at)};
            l->RSSetViewports(1, &v);
            l->RSSetScissorRects(1, &sc);
            l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
            l->DrawInstanced(3, 1, 0, 0);
        }
        b.Transition.pResource = maskRoom.Get();
        l->ResourceBarrier(1, &b);
        if (mc.decoy) {  // (the producer's shape into a target no reader names, a depth target bound with it)
            l->SetPipelineState(decoyPso.Get());
            l->OMSetRenderTargets(1, &decoyRtv, FALSE, &decoyDsv);
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{e * kEye * 0.5f, 0, kEye * 0.5f, kEye * 0.5f, 0, 1};
                const D3D12_RECT sc{LONG(e * kEye / 2), 0, LONG((e + 1) * kEye / 2), LONG(kEye / 2)};
                l->RSSetViewports(1, &v);
                l->RSSetScissorRects(1, &sc);
                l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
                l->DrawInstanced(3, 1, 0, 0);
            }
        }
        // (halfRes: the hi-Z reader, the same register naming the depth room; first every other frame, so both values
        // are read back)
        auto hiz = [&] {
            l->SetPipelineState(hizPso.Get());
            l->SetGraphicsRootSignature(matRoot.Get());
            l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 768);
            l->SetGraphicsRootDescriptorTable(1, gpuAt(0));
            l->OMSetRenderTargets(1, &hizRtv, FALSE, nullptr);
            eyes([&](int) { l->DrawInstanced(12, 1, 0, 0); });
        };
        if (mc.halfRes && (mc.hizFirst || frameNo % 2)) hiz();
        l->SetPipelineState(matPso.Get());
        l->SetGraphicsRootSignature(matRoot.Get());
        l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 512);
        l->SetGraphicsRootDescriptorTable(1, gpuAt(0));
        l->OMSetRenderTargets(1, &rt[2], FALSE, nullptr);
        if (mc.stereo) {  // (one draw, both eyes: two viewports side by side, the eye from the instance)
            const D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                         {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            const D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            l->RSSetViewports(2, v);
            l->RSSetScissorRects(2, sc);
            if (mc.indirect && matArgs) {
                l->ExecuteIndirect(matSig.Get(), 2, matArgs.Get(), 0, nullptr, 0);
                l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 512);  // (as a game must)
            } else {
                l->DrawInstanced(12, 2, 0, 0);
                if (mc.twoBuffers) {
                    l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + (mc.sameBuffer ? 512 : 1024));
                    l->DrawInstanced(12, 2, 0, 0);
                }
            }
        } else {
            eyes([&](int) { l->DrawInstanced(12, 1, 0, 0); });
        }
        if (mc.halfRes && !mc.hizFirst && !(frameNo % 2)) hiz();
        if (postOn) {  // (ACE's post: many full-screen passes a frame, each table remade in the heap tail)
            D3D12_RESOURCE_BARRIER cb2{};
            cb2.Transition = {colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &cb2);
            l->SetPipelineState(postPso.Get());
            l->SetGraphicsRootSignature(postRoot.Get());
            l->SetGraphicsRootDescriptorTable(0, gpuAt(3000));
            l->OMSetRenderTargets(1, &postRtv, FALSE, nullptr);
            const D3D12_VIEWPORT whole{0, 0, float(kAtlasW), float(kEye), 0, 1};
            const D3D12_RECT wholeRect{0, 0, LONG(kAtlasW), LONG(kEye)};
            l->RSSetViewports(1, &whole);
            l->RSSetScissorRects(1, &wholeRect);
            for (int p = 0; p < mc.postPasses; ++p) l->DrawInstanced(3, 1, 0, 0);
            std::swap(cb2.Transition.StateBefore, cb2.Transition.StateAfter);
            l->ResourceBarrier(1, &cb2);
        }
        D3D12_RESOURCE_BARRIER back[2] = {b, b};
        back[0].Transition.pResource = depthRoom.Get();
        for (auto& x : back) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        l->ResourceBarrier(2, back);
        l->Close();
        ID3D12CommandList* ls[2] = {l, nullptr};
        if (mc.msaa) ls[0] = msaaDepth.list.Get(), ls[1] = l;
        r.queue->ExecuteCommandLists(mc.msaa ? 2 : 1, ls);
        r.queue->Signal(r.fence.Get(), ++r.value);
        done[k] = r.value;
        if (!mc.inFlight) r.wait();
    };
    mv::Geometry g;
    g.box = 0.25;
    g.centre[1][0] = 0.05f;
    mv::Geometry used = g;
    used.eyeW = used.eyeH = kEye;
    mv::focus_size(used, mc.density, 0);
    float rr[mv::kRows * 4];
    mv::remap_rows(used, true, rr);
    auto frames = [&](int most, bool untilResolved) {
        const uint64_t perEye0 = mv::count(mv::kPerEyeTwins);
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        for (int f = 0; f < most && std::chrono::steady_clock::now() < by; ++f) {
            mv::frame_from(g, mc.density, 0);
            record();
            if (untilResolved && mc.on && mv::screen_mask_counts().resolvedBits && f > 12) break;
            if (mv::count(mv::kPerEyeTwins) == perEye0 && f < 30)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        mv::frame_from(g, mc.density, 0);  // (one frame more drawn with the last decision)
        record();
        r.wait();
    };
    // (focus textures: the focus views' size as made, the colour's focus texture read in place of slice 1)
    UINT sw = kAtlasW;
    auto focus_views = [&](ID3D12Resource* room) {
        if (!mc.focusTextures) return read_slice(r, room, 1);
        std::vector<float> f;
        uint32_t fw = 0, fh = 0;
        mv::focus_textures_size(fw, fh);
        if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(room); t && fw) {
            UINT w = 0, h = 0;
            const std::vector<uint8_t> b = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
            f.resize(b.size() / 4);
            std::memcpy(f.data(), b.data(), b.size());
            used.focusW = fw, used.focusH = fh, used.capped = false, used.companion = true;
            mv::remap_rows(used, true, rr);
            sw = w;
        }
        return f;
    };
    // Focus pixels against the analytic mask (wrong), and against the eye's own mask at their eye pixel (magnified).
    auto measure = [&](int& wrong, int& magnified, double (&edge)[2]) {
        const std::vector<float> s1 = focus_views(colourRoom.Get()), s0 = read_slice(r, colourRoom.Get(), 0);
        if (s1.size() < size_t(sw) * used.focusH * 4) return wrong = magnified = -1, -1;
        wrong = magnified = 0;
        out.pixels = out.launchLayoutWrong = 0;
        const double share = mc.live > 0 ? mc.live : 1.0;
        for (int& q : out.quadWrong) q = 0;
        for (int e = 0; e < 2; ++e) {
            const float* m = rr + 8 + 8 * e;
            int edges = 0;
            double sum = 0;
            for (UINT y = 0; y < used.focusH; ++y) {
                int firstZero = -1;
                for (UINT x = 0; x < used.focusW; ++x) {
                    const UINT ax = e * used.focusW + x;
                    const double eyeAx = m[2] + (ax + 0.5 - m[0]) * m[4], eyeAy = m[3] + (y + 0.5 - m[1]) * m[5];
                    const float got = s1[(y * sw + ax) * 4];
                    const int bad = got == (eyeAx - e * kEye < kMaskEdgePx ? 1.0f : 0.0f) ? 0 : 1;
                    wrong += bad;
                    out.quadWrong[(x * 2 >= used.focusW ? 1 : 0) + (y * 2 >= used.focusH ? 2 : 0)] += bad;
                    // (live: the eyes' texture holds them packed into the region, at the atlas's pixel x the share)
                    magnified +=
                        got == s0[(static_cast<UINT>(eyeAy * share) * kAtlasW + static_cast<UINT>(eyeAx * share)) * 4]
                            ? 0
                            : 1;
                    out.launchLayoutWrong +=
                        got == s0[(static_cast<UINT>(eyeAy) * kAtlasW + static_cast<UINT>(eyeAx)) * 4] ? 0 : 1;
                    ++out.pixels;
                    if (firstZero < 0 && got == 0.0f && x > 0 && s1[(y * sw + ax - 1) * 4] == 1.0f)
                        firstZero = static_cast<int>(x);
                }
                if (firstZero > 0) {
                    sum += (m[2] + (e * used.focusW + firstZero - m[0]) * m[4] - e * kEye) / kEye;
                    ++edges;
                }
            }
            edge[e] = edges ? sum / edges : -1;
        }
        int eyes = 0;
        for (int e = 0; e < 2; ++e)
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kEye; ++x)
                    eyes += s0[(y * kAtlasW + e * kEye + x) * 4] == (x + 0.5 < kMaskEdgePx ? 1.0f : 0.0f) ? 0 : 1;
        return eyes;
    };
    if (mc.live > 0) {  // (live eyes: ACE's rule for the producer, the other two passes kept)
        mv::live_eyes_for_tests(true);
        mv::LiveRule ux;
        ux.stage = mv::kLiveStagePs;
        ux.shader = mv::live_hash(shadowPs.data(), shadowPs.size());
        ux.rows = 6, ux.row = 4, ux.components = 1 | 4, ux.op = mv::kLiveScaleX;
        mv::LiveRule uy = ux;
        uy.components = 2 | 8, uy.op = mv::kLiveScaleY;
        mv::LiveRule keepDepth = ux;
        keepDepth.shader = mv::live_hash(depthPs.data(), depthPs.size());
        keepDepth.op = mv::kLiveKeep, keepDepth.rows = 1, keepDepth.row = 0, keepDepth.components = 0;
        // (the material's screen size as ACE's renderPassData 98.zw: x, y by the share for the eyes)
        mv::LiveRule matX = ux;
        matX.shader = mv::live_hash(matPs.data(), matPs.size());
        matX.row = 3, matX.components = 1, matX.op = mv::kLiveScaleX;
        mv::LiveRule matY = matX;
        matY.components = 2, matY.op = mv::kLiveScaleY;
        mv::set_live_constants({ux, uy, keepDepth, matX, matY});
        mv::live_eyes_settle(1);
        frames(30, false);  // (the twins made, the masks resolved at the launch size first)
        mv::set_eye_region(mc.live, mc.live);
        frames(40, false);
        const mv::LiveEyesState st = mv::live_eyes_state();
        out.liveOn = st.hold == 0 && st.liveW && st.liveW < st.launchW;
    }
    if (mc.dump) {  // (the live dump, or at the launch size: recorded at the producer's focus redraws, read 8 frames on)
        const int notRead0 = mv::shadow_dump_not_read_for_tests();
        const char* when = mc.live > 0 ? "live" : "launch";
        char needle[64];
        std::snprintf(needle, sizeof(needle), "shadow dump %s: written", when);
        const int written0 = log_count_here(needle);
        mv::set_shadow_dump(true);
        frames(4, false);  // (the producer's textures noted)
        mv::shadow_dump_for_tests(mc.dumpAfterFrame ? 3 : mc.dumpEyeOnlyOff ? 4 : mc.live > 0 ? 2 : 1);
        frames(80, false);  // (asked, recorded, read; or, with no producer, the after-frame dump at 60 frames)
        out.dumpNotRead = mv::shadow_dump_not_read_for_tests() - notRead0;
        out.dumpWritten = log_count_here(needle) - written0;
        mv::set_shadow_dump(false);
    }
    frames(400, true);
    if (mc.halfRes) frames(16, false);  // (both values read back a few times over: the alternation settled)
    out.counts = mv::screen_mask_counts();
    out.eyesWrong = measure(out.focusWrong, out.magnifiedWrong, out.edge);
    int quads[4];
    std::memcpy(quads, out.quadWrong, sizeof(quads));  // (the later measures' own counts not kept)
    out.focusPx = focus_views(colourRoom.Get());
    {
        const mv::FocusGroupCounts grp1 = mv::focus_group_counts();
        out.grouped = grp1.draws - grp0.draws;
        out.keptIndirect = (grp1.kept[6] - grp0.kept[6]) + (grp1.kept[7] - grp0.kept[7]);
        out.oursFlushes = grp1.flushes[12] - grp0.flushes[12];
    }
    if (mc.halfRes) {  // the hi-Z reader's focus views: its eye texture at their eye pixel (untouched)
        // (focus textures: its focus views in its own focus texture, `sw` wide; none: counted as all wrong)
        const std::vector<float> s1 = focus_views(hizOut.Get()), s0 = read_slice(r, hizOut.Get(), 0);
        out.hizWrong = 0;
        out.hizPixels = 0;
        for (int e = 0; e < 2 && s1.size() >= size_t(sw) * used.focusH * 4; ++e) {
            const float* m = rr + 8 + 8 * e;
            for (UINT y = 0; y < used.focusH; ++y)
                for (UINT x = 0; x < used.focusW; ++x) {
                    const UINT ax = e * used.focusW + x;
                    const double eyeAx = m[2] + (ax + 0.5 - m[0]) * m[4], eyeAy = m[3] + (y + 0.5 - m[1]) * m[5];
                    out.hizWrong +=
                        s1[(y * sw + ax) * 4] == s0[(static_cast<UINT>(eyeAy) * kAtlasW + static_cast<UINT>(eyeAx)) * 4]
                            ? 0
                            : 1;
                    ++out.hizPixels;
                }
        }
    }
    if (mc.p6) {  // the GPU profile's P6: as a refused producer leaves it (not counted), then the masks again in P0
        const uint64_t refusedP6 = mv::screen_mask_counts().producerRefused;
        prof::test_phase(prof::kP6);
        frames(6, false);
        double edge[2];
        measure(out.p6Wrong, out.p6Magnified, edge);
        out.p6Refused = mv::screen_mask_counts().producerRefused - refusedP6;
        prof::test_phase(-1);
        frames(6, false);
        int magnified = 0;
        measure(out.p6BackWrong, magnified, edge);
    }
    if (mc.producerStops) {  // ACE's race: the producer gone, no slot resolved, the materials still read the mask
        const mv::DoublingCounts d0 = mv::doubling_counts();
        const mv::FocusCullCounts c0 = mv::focus_cull_counts();
        producerOn = false;
        frames(40, false);  // (past the coverage gate's 30 frames: shown only if every stereo draw drew them)
        out.stopBits = mv::screen_mask_counts().resolvedBits;
        const mv::DoublingCounts d1 = mv::doubling_counts();
        const mv::FocusCullCounts c1 = mv::focus_cull_counts();
        out.stopBlockers = d1.blockers - d0.blockers;
        out.stopEyeMasks = c1.splitEyeMasks - c0.splitEyeMasks;
        out.splitDraws = c1.splitDraws - c0.splitDraws;
        out.stopReady = mv::focus_ready();
        int wrong = 0;
        double edge[2];
        measure(wrong, out.stopMagnified, edge);
        producerOn = true;
    }
    if (mc.on && !mc.nonRoomDepth && !mc.halfRes) {  // a draw whose index isn't the value resolved: the eye mask
        cbWords[128 + 21] = kMaskIndex + 1;
        record();
        r.wait();
        int magnified = 0;
        double edge[2];
        measure(out.otherIndexWrong, magnified, edge);
        cbWords[128 + 21] = kMaskIndex;
    }
    if (mc.postPasses) {  // frames in flight with the post load: every pass doubled, none left for want of slots
        mv::post_any_adapter(true);
        mv::set_post_chain(true);
        postOn = true;
        frames(4, false);  // (settle)
        const uint64_t d0 = mv::count(mv::kPostDraws), f0 = mv::count(mv::kPostRingFull), h0 = mv::count(mv::kPostHeld);
        out.postFrames = 30;
        for (int f = 0; f < out.postFrames; ++f) {
            mv::frame_from(g, mc.density, 0);
            record();
        }
        r.wait();
        out.postDoubled = mv::count(mv::kPostDraws) - d0;
        out.postRingFull = mv::count(mv::kPostRingFull) - f0;
        out.postHeld = mv::count(mv::kPostHeld) - h0;
        postOn = false;
        mv::set_post_chain(false);
        int magnified = 0;
        double edge[2];
        frames(2, false);
        measure(out.focusWrong, magnified, edge);  // (the masks still right beside the post load)
    }
    if (mc.churn) {
        // The game lets its mask texture go (the GPU idle, as a game must before) and makes another at the same index:
        // our tables' reference keeps the old one alive for the frames that may still read it.
        r.wait();
        ID3D12Resource* old = maskRoom.Get();
        old->AddRef();
        maskRoom.Reset();
        const ULONG others = old->Release();  // (the references left: ours, when held)
        out.held = others > 0;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &maskDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&maskRoom));
        views(heapNow);
        frames(12, false);  // (in flight, the new texture resolved again)
        // ... then the lists move to a heap made now: its table slots written at its creation.
        ComPtr<ID3D12DescriptorHeap> later;
        r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&later));
        views(later.Get());
        heapNow = later.Get();
        frames(12, false);
        int magnified = 0;
        double edge[2];
        measure(out.churnWrong, magnified, edge);
        heapNow = big.Get();  // (the later heap released at the run's end, the GPU idle)
    }
    r.wait();
    cb->Unmap(0, nullptr);
    out.refused = mv::screen_mask_counts().producerRefused - refused0;
    out.removed = r.device->GetDeviceRemovedReason() != S_OK;
    char when[64];
    std::snprintf(when, sizeof(when), "screen masks %s%s%s%s%s%s%s%s", mc.on ? "on" : "off", mc.stereo ? " stereo" : "",
                  mc.churn ? " churn" : "", mc.halfRes ? " half" : "", mc.hizFirst ? " hiz first" : "",
                  mc.decoy ? " decoy" : "",
                  mc.normals ? " normals"
                  : mc.msaa  ? (mc.fillOwnList ? " msaa" : " msaa as before")
                             : "",
                  mc.producerStops ? (mc.masksBlock ? " split stop old" : " split stop") : "");
    out.errors = errors(when);
    std::memcpy(out.quadWrong, quads, sizeof(quads));
    if (mc.dump && mc.live <= 0) mv::live_eyes_for_tests(false);
    if (mc.live > 0) {  // (back to the launch size, the rules and live eyes off)
        mv::set_eye_region(1, 1);
        frames(4, false);
        mv::set_live_constants({});
        mv::live_eyes_settle(30);
        mv::live_eyes_for_tests(false);
    }
    mv::set_screen_masks(false);
    mv::set_tail_wanted(0);
    if (mc.split) mv::set_focus_cull(0, 0);
    mv::set_mask_writers(false);
    mv::set_msaa_depth_fill_own_list(false);
    mv::set_msaa_depth_room_for_tests(nullptr);
    mv::set_focus_group(true);
    if (mc.focusTextures) {
        mv::set_focus_textures(false);
        mv::focus_textures_scale_off(false);
        mv::focus_textures_settle_ms(500);
        mv::Geometry g0;
        g0.box = 0.25;
        mv::frame_from(g0, 4.0, 0);  // (the set let go)
    }
    return out;
}

}  // namespace mv12test
