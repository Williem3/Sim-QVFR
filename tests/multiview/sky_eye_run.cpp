// The sky eye fix's measurement through the real hooks on WARP: a compute pass of ours in the shape a game's sky
// takes (a grid of view rays, origin + id.x dx + id.y dy, written into a map) and a stereo sky that samples that map
// at each eye's own screen UV, its eyes projecting with their own rows. The service must find both by structure, copy
// the grid's and the eyes' rows out of their root constant buffers and say whose grid it is, with the edges set here.
#include "multiview/sky_eye_run.h"
#include "multiview/sky_eye_logic.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"

namespace mv12test {

namespace {

constexpr char kGridCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 pos; float p1; float3 dx; float p2; float3 dy; uint n;
                           float4 r4; float4 para; };
RWTexture2D<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    float3 ray;
    if (para.x != 0) {
        const float2 q = float2(id.xy) / para.y - 1;
        ray = float3(q.x, 0.5 - dot(q, q) * 0.5, q.y);
    } else {
        ray = origin + float(id.x) * dx + float(id.y) * dy;
    }
    map[id.xy] = float4(normalize(ray) * 0.5 + 0.5, 1);
})";
constexpr char kSkyVs[] = R"(
cbuffer Pass : register(b1) { float4 pad0[5]; float4 viewL[4]; float4 pad1[4]; float4 projL[4]; float4 pad2[89];
                              float4 viewR[4]; float4 projR[4]; };
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; float3 dir : TEXCOORD2; float2 uv : TEXCOORD0; };
O main(float3 p : POSITION, uint inst : SV_InstanceID) {
    float4 V[4], P[4];
    [branch] if ((inst & 1) == 0) { V = viewL; P = projL; } else { V = viewR; P = projR; }
    float v[4];
    for (int k = 0; k < 4; ++k) v[k] = p.x * V[k].x + p.y * V[k].y + p.z * V[k].z;
    const float cx = v[0] * P[0].x + v[1] * P[0].y + v[2] * P[0].z + v[3] * P[0].w;
    const float cy = v[0] * P[1].x + v[1] * P[1].y + v[2] * P[1].z + v[3] * P[1].w;
    const float cw = v[0] * P[3].x + v[1] * P[3].y + v[2] * P[3].z + v[3] * P[3].w;
    O o;
    o.pos = float4(cx, cy, 1e-6 * cw, cw);
    o.vp = inst & 1;
    o.dir = p;
    o.uv = float2(cx / cw * 0.5 + 0.5, 0.5 - cy / cw * 0.5);
    return o;
})";
constexpr char kSkyPs[] = R"(
Texture2D<float4> map : register(t0);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, nointerpolation uint vp : SV_ViewportArrayIndex, float3 dir : TEXCOORD2,
            float2 uv : TEXCOORD0) : SV_Target {
    return map.Sample(s, uv) + float4(dir * 0, 0);
})";
constexpr UINT kGridW = 40, kGridH = 32;

// The Pass rows of both eyes' projections (as kSkyVs reads them).
void eye_rows(float* rows, const mv::SkyEyeProjection& p, int viewRow, int projRow) {
    for (int k = 0; k < 4; ++k)
        for (int c = 0; c < 3; ++c) rows[(viewRow + k) * 4 + c] = static_cast<float>(p.view[k][c]);
    const int at[3] = {projRow, projRow + 1, projRow + 3};  // (x, y, w; z unused)
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 4; ++k) rows[at[r] * 4 + k] = static_cast<float>(p.proj[r][k]);
}

// The angles of the last verdict line's "<what> a b c d" edges.
bool edges_of(const std::string& line, const char* what, double (&e)[4]) {
    const size_t at = line.find(what);
    return at != std::string::npos &&
           sscanf_s(line.c_str() + at + std::strlen(what), " %lf %lf %lf %lf", &e[0], &e[1], &e[2], &e[3]) == 4;
}

struct SkyRun {
    std::string line;
    bool found = false;
};
// Frames of one setup: the grid made for `gridEye` (or none dispatched), the eyes `eyes`.
SkyRun sky_run(Run& r, const SkyEyeSpec (&eyes)[2], const SkyEyeSpec* gridEye, uint32_t gridW) {
    SkyRun out;
    std::string err;
    const auto cs = dxil::compile_hlsl(kGridCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const auto vs = dxil::compile_hlsl(kSkyVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
    const auto ps = dxil::compile_hlsl(kSkyPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    if (cs.empty() || vs.empty() || ps.empty()) {
        std::printf("     sky: compile failed: %s\n", err.c_str());
        return out;
    }
    // The grid's root: its constants a root CBV (b1), its map a UAV table (u1). The sky's: its pass a root CBV (b1),
    // the map an SRV table (t0), a static sampler.
    const D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0},
        srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER gp[2] = {}, sp[2] = {};
    gp[0].ParameterType = sp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    gp[0].Descriptor = sp[0].Descriptor = {1, 0};
    gp[1].ParameterType = sp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    gp[1].DescriptorTable = {1, &uavRange};
    sp[1].DescriptorTable = {1, &srvRange};
    sp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto gBlob = serialize({2, gp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const auto sBlob = serialize({2, sp, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    ComPtr<ID3D12RootSignature> gRoot, sRoot;
    r.device->CreateRootSignature(0, gBlob.data(), gBlob.size(), IID_PPV_ARGS(&gRoot));
    r.device->CreateRootSignature(0, sBlob.data(), sBlob.size(), IID_PPV_ARGS(&sRoot));
    ComPtr<ID3D12PipelineState> grid, sky;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = gRoot.Get();
        d.CS = {cs.data(), cs.size()};
        r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&grid));
    }
    {
        const D3D12_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = sRoot.Get();
        d.VS = {vs.data(), vs.size()};
        d.PS = {ps.data(), ps.size()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = FALSE;
        d.InputLayout = {layout, 1};
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;
        const uint64_t twins0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused);
        r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&sky));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // (the compute worker's reading of the grid's shader)
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           gridW,
                           kGridH,
                           1,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> map, colour, cb, vb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&map));
    td.Width = kAtlasW, td.Height = kEye, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colour));
    constexpr UINT kPassBytes = 128 * 16, kGridBytes = 256, kVerts = 6;
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 kPassBytes + kGridBytes + kVerts * 12,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    {
        uint8_t* m = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&m));
        std::memset(m, 0, static_cast<size_t>(bd.Width));
        float* pass = reinterpret_cast<float*>(m);
        eye_rows(pass, sky_projection(eyes[0]), 5, 13);
        eye_rows(pass, sky_projection(eyes[1]), 106, 110);
        float* g = reinterpret_cast<float*>(m + kPassBytes);
        if (gridEye) {
            const mv::SkyGrid gr = sky_grid_for(*gridEye, gridW, kGridH, 2.0);
            for (int c = 0; c < 3; ++c)
                g[c] = static_cast<float>(gr.origin[c]), g[8 + c] = static_cast<float>(gr.dx[c]),
                g[12 + c] = static_cast<float>(gr.dy[c]);
        }
        // (the sky: two triangles of directions across both eyes' frustums)
        const float verts[kVerts * 3] = {-3, -3, 1, 3, -3, 1, -3, 3, 1, 3, -3, 1, 3, 3, 1, -3, 3, 1};
        std::memcpy(m + kPassBytes + kGridBytes, verts, sizeof(verts));
        cb->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> heap, rtvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    r.device->CreateUnorderedAccessView(map.Get(), nullptr, &uv, at);
    at.ptr += inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    r.device->CreateShaderResourceView(map.Get(), &sv, at);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateRenderTargetView(colour.Get(), nullptr, rtv);
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = heap->GetGPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu1{gpu0.ptr + inc};
    auto record = [&] {
        ID3D12GraphicsCommandList* l = r.list.Get();
        r.allocator->Reset();
        l->Reset(r.allocator.Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heap.Get()};
        l->SetDescriptorHeaps(1, hs);
        if (gridEye) {
            l->SetPipelineState(grid.Get());
            l->SetComputeRootSignature(gRoot.Get());
            l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + kPassBytes);
            l->SetComputeRootDescriptorTable(1, gpu0);
            l->Dispatch((gridW + 7) / 8, (kGridH + 7) / 8, 1);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {map.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        l->ResourceBarrier(1, &b);
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VERTEX_BUFFER_VIEW vbv{cb->GetGPUVirtualAddress() + kPassBytes + kGridBytes, kVerts * 12, 12};
        l->IASetVertexBuffers(0, 1, &vbv);
        l->SetPipelineState(sky.Get());
        l->SetGraphicsRootSignature(sRoot.Get());
        l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        l->SetGraphicsRootDescriptorTable(1, gpu1);
        const D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                     {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        const D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        l->RSSetViewports(2, v);
        l->RSSetScissorRects(2, sc);
        l->DrawInstanced(kVerts, 2, 0, 0);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        l->Close();
        ID3D12CommandList* ls[] = {l};
        r.queue->ExecuteCommandLists(1, ls);
        r.wait();
    };
    mv::Geometry g;
    g.box = 0.5;
    const char* kGrid = "d3d12 multiview: sky eye: grid: ";
    const char* kNone = "d3d12 multiview: sky eye: no ray grid";
    const int grid0 = log_count_here(kGrid), none0 = log_count_here(kNone);
    mv::set_focus_textures(true);   // (the graphics root CBVs followed, as a game's focus textures have them)
    for (int f = 0; f < 80; ++f) {  // (the no-grid line after 60 frames read without a grid)
        mv::frame_from(g, 2.0, 0);
        record();
    }
    mv::set_focus_textures(false);
    out.line = log_count_here(kGrid) > grid0   ? log_last_here(kGrid)
               : log_count_here(kNone) > none0 ? log_last_here(kNone)
                                               : "";
    out.found = log_count("d3d12 multiview: sky eye: pipeline ") > 0;
    return out;
}

}  // namespace

void sky_eye_run_checks(Run& r, const std::function<int(const char*)>& errors) {
    mv::set_stages(mv::kStagePost, false);
    const SkyEyeSpec left = sky_fov(55.08, 45.54, 44.55, 44.55), right = sky_fov(45.54, 55.08, 44.55, 44.55);
    const SkyEyeSpec sym = sky_fov(50.31, 50.31, 44.55, 44.55), centre = sky_fov(55.08, 55.08, 44.55, 44.55);
    const SkyEyeSpec uneven[2] = {left, right}, same[2] = {sym, sym};
    // The grid made for the left eye: its edges the left eye's, the right eye's mirrored, the verdict the left eye's.
    {
        const SkyRun run = sky_run(r, uneven, &left, kGridW);
        double gridE[4] = {}, rightE[4] = {};
        const bool edges = edges_of(run.line, "grid ", gridE) && edges_of(run.line, "right eye ", rightE);
        const bool ok =
            run.found && run.line.find("grid: 1 dispatch(es) a frame with 1 buffer(s)") != std::string::npos &&
            run.line.find("it is the left eye's") != std::string::npos && edges && std::fabs(gridE[0] + 55.08) < 0.3 &&
            std::fabs(gridE[1] - 45.54) < 0.3 && std::fabs(rightE[0] + 45.54) < 0.05 &&
            std::fabs(rightE[1] - 55.08) < 0.05 && run.line.find("map 40x32") != std::string::npos;
        std::printf(
            "d3d12 multiview gate sky eye grid left: sky found %d, edges grid %.2f %.2f right eye %.2f %.2f; "
            "line \"%s\" -> %s\n",
            run.found, gridE[0], gridE[1], rightE[0], rightE[1], run.line.c_str(), ok ? "PASS" : "CHECK");
        check(ok, "sky eye: the left eye's grid measured and named on WARP");
    }
    // The centre's grid (both eyes' span), and symmetric eyes (the grid fits both).
    {
        const SkyRun c = sky_run(r, uneven, &centre, 2 * kGridW);
        const SkyRun s = sky_run(r, same, &sym, kGridW);
        const bool ok = c.line.find("it is the centre's") != std::string::npos &&
                        s.line.find("the grid fits each eye") != std::string::npos;
        std::printf("d3d12 multiview gate sky eye grid centre and symmetric: \"%s\"; \"%s\" -> %s\n", c.line.c_str(),
                    s.line.c_str(), ok ? "PASS" : "CHECK");
        check(ok, "sky eye: a centred grid and symmetric eyes named on WARP");
    }
    // Control: no grid dispatched: the line says no grid was read and takes the left eye's projection.
    {
        const SkyRun run = sky_run(r, uneven, nullptr, kGridW);
        const bool fails = run.line.find("no ray grid's constants read with the sky drawn") != std::string::npos &&
                           run.line.find("taken as the left eye's") != std::string::npos;
        std::printf("d3d12 multiview gate sky eye control: no grid dispatched: \"%s\" -> %s\n", run.line.c_str(),
                    fails ? "FAIL as it must" : "CHECK");
        check(fails, "sky eye control: without the grid's dispatch the line says so and falls back");
    }
    check(errors("sky eye") == 0, "sky eye: no debug layer error copying the rows");
    mv::set_stages(0, true);
}

}  // namespace mv12test
