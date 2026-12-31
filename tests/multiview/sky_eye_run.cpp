// The sky eye fix's measurement through the real hooks on WARP: a compute pass of ours in the shape a game's sky
// takes (a grid of view rays, origin + id.x dx + id.y dy, written into a map) and a stereo sky that samples that map
// at each eye's own screen UV, its eyes projecting with their own rows. The service must find both by structure, copy
// the grid's and the eyes' rows out of their root constant buffers and say whose grid it is, with the edges set here.
#include "multiview/sky_eye_run.h"

#include <array>
#include <fstream>
#include "multiview/sky_eye_logic.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/service.h"
#include "engine/d3d12_multiview_live_consts.h"

namespace mv12test {

namespace {

constexpr char kGridCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 pos; float p1; float3 gridDx; float p2; float3 dy; uint n;
                           float4 r4; float4 para; };
RWTexture2D<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    float3 ray;
    if (para.x != 0) {
        const float2 q = float2(id.xy) / para.y - 1;
        ray = float3(q.x, 0.5 - dot(q, q) * 0.5, q.y);
    } else {
        ray = origin + float(id.x) * gridDx + float(id.y) * dy;
    }
    map[id.xy] = float4(normalize(ray) * 0.5 + 0.5, 1);
})";
// The grid writing a structured buffer through a root UAV: its map's size is nothing the service follows.
constexpr char kGridBufferCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 pos; float p1; float3 gridDx; float p2; float3 dy; uint n;
                           float4 r4; float4 para; };
RWStructuredBuffer<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    float3 ray;
    if (para.x != 0) {
        ray = float3(id.x, 0, 1);
    } else {
        ray = origin + float(id.x) * gridDx + float(id.y) * dy;
    }
    map[id.y * 64 + id.x] = float4(normalize(ray) * 0.5 + 0.5, 1);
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
// The sky by an index (as ACE's, its maps by a renderPassData row): the map at maps[idx.y], row 89.
constexpr char kSkyBindlessPs[] = R"(
cbuffer Pass : register(b1) { float4 pad[89]; uint4 idx; };
Texture2D<float4> maps[] : register(t0, space1);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, nointerpolation uint vp : SV_ViewportArrayIndex, float3 dir : TEXCOORD2,
            float2 uv : TEXCOORD0) : SV_Target {
    return maps[NonUniformResourceIndex(idx.y)].Sample(s, uv) + float4(dir * 0, 0);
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
    int lines = 0, linesAfter = 0;    // grid lines said over the run, and after the switch (`gridAfter`)
    std::vector<float> pixels;        // the eyes' target, slice 0, as drawn last
    uint64_t ahead = 0, inPlace = 0;  // (`live`) the grid's patches gone ahead, in place
    int mapWrong = -1;                // (`second`) texels of the map the game's second dispatch didn't write right
    int heldWrong = -1;               // (`gap`) frames during and after the gap whose right-eye row wasn't a remap
};
// A run's options: the eyes' projections jittered (an 8-frame pattern, as a temporal AA's), the grid switched to
// `gridAfter` half way, a second dispatch of the game's (the map cleared between, no argument set again) after the
// one ours follows, the grid's map a structured buffer through a root UAV.
struct SkyOpts {
    bool jitter = false;
    const SkyEyeSpec* gridAfter = nullptr;
    bool second = false;
    bool bufferMap = false;
    bool paraboloid = false;    // a second dispatch of the grid's shader drawing its other map (its switch row 1)
    bool gap = false;           // the grid not dispatched for 10 frames half way (its rows read missing a while)
    bool otherTexture = false;  // the sky samples another texture than the grid's map at the eye's UV
    bool bindless = false;      // the sky samples its map by an index from its pass row 89 (a bindless table)
    bool mixed = false;         // a second sky pipeline drawn too, sampling another texture at the eye's UV
    bool untilRemap = false;    // up to 20 s more until the right eye's row is a remap (a loaded machine's frames)
    // live eyes at 50% with a rule on the grid's constants: 1 patched in place, 2 ahead (patch ahead on); 3 in place,
    // the rule on a value the grid reads (origin.x: the picture changes)
    int live = 0;
};
// Frames of one setup: the grid made for `gridEye` (or none dispatched), the eyes `eyes`; at least 80 frames and
// 2 s (the line says itself at most once a second; WARP draws a frame in a few ms), and as long again after a switch.
SkyRun sky_run(Run& r, const SkyEyeSpec (&eyes)[2], const SkyEyeSpec* gridEye, uint32_t gridW, const SkyOpts& so = {}) {
    SkyRun out;
    const int found0 = log_count("d3d12 multiview: sky eye: pipeline ");  // (said once its twin is made)
    std::string err;
    const auto cs =
        dxil::compile_hlsl(so.bufferMap ? kGridBufferCs : kGridCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const auto vs = dxil::compile_hlsl(kSkyVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
    const auto ps = dxil::compile_hlsl(so.bindless ? kSkyBindlessPs : kSkyPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    if (cs.empty() || vs.empty() || ps.empty()) {
        std::printf("     sky: compile failed: %s\n", err.c_str());
        return out;
    }
    if (so.live) {  // (before the buffers: the grid's constants seen made, an upload heap's)
        mv::live_eyes_for_tests(true);
        mv::LiveRule rule;
        rule.stage = mv::kLiveStageCs;
        rule.shader = mv::live_hash(cs.data(), cs.size());
        rule.reg = 1, rule.rows = 4, rule.row = 0;
        rule.components = so.live == 3 ? 1 : 8;  // (p0: a padding the grid doesn't read; every row copied)
        rule.op = mv::kLiveInvX;
        mv::LiveRule known;  // (the sky's draw reviewed: nothing to change, so its pass keeps the region)
        known.rows = 1, known.op = mv::kLiveKeep;
        known.stage = mv::kLiveStageVs, known.shader = mv::live_hash(vs.data(), vs.size());
        mv::LiveRule knownPs = known;
        knownPs.stage = mv::kLiveStagePs, knownPs.shader = mv::live_hash(ps.data(), ps.size());
        mv::set_live_constants({rule, known, knownPs});
        mv::live_eyes_settle(1);
        mv::set_eye_region(0.5, 0.5);
        mv::set_live_patch_ahead(so.live == 2);
    }
    // The grid's root: its constants a root CBV (b1), its map a UAV table (u1). The sky's: its pass a root CBV (b1),
    // the map an SRV table (t0), a static sampler.
    const D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0},
        srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, so.bindless ? UINT_MAX : 1, 0, so.bindless ? 1u : 0u, 0};
    D3D12_ROOT_PARAMETER gp[2] = {}, sp[2] = {};
    gp[0].ParameterType = sp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    gp[0].Descriptor = sp[0].Descriptor = {1, 0};
    gp[1].ParameterType = sp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    gp[1].DescriptorTable = {1, &uavRange};
    if (so.bufferMap) gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, gp[1].Descriptor = {1, 0};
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
    ComPtr<ID3D12PipelineState> grid, sky, sky2;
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
        if (so.mixed) r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&sky2));  // (a pipeline of its own)
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // (the compute worker's reading of the grid's shader)
    if (mv::sky_eye_measuring_for_tests()) {  // (the sky's shaders read on the packing worker: busy under a full run)
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((!mv::sky_eye_known_for_tests(sky.Get()) || (sky2 && !mv::sky_eye_known_for_tests(sky2.Get())) ||
                !mv::sky_eye_grid_known_for_tests(grid.Get())) &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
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
    ComPtr<ID3D12Resource> map, colour, cb, vb, mapBuffer, paraCb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&map));
    {
        const D3D12_RESOURCE_DESC mb{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     64 * 64 * 16,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &mb, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&mapBuffer));
    }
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
    {  // (the paraboloid's constants: row 5.x 1, its rays elsewhere)
        D3D12_RESOURCE_DESC pd = bd;
        pd.Width = 256;
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&paraCb));
        float* m = nullptr;
        paraCb->Map(0, nullptr, reinterpret_cast<void**>(&m));
        std::memset(m, 0, 256);
        m[0] = 7, m[8] = 0.5f, m[13] = 0.25f, m[20] = 1, m[21] = 32;
        paraCb->Unmap(0, nullptr);
    }
    // The constants: both eyes' rows (jittered: the projections' offset terms by an 8-frame pattern), the grid's.
    mv::SkyGrid gridNow{};
    auto fill = [&](const SkyEyeSpec* gridFor, int frame) {
        uint8_t* m = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&m));
        std::memset(m, 0, static_cast<size_t>(bd.Width));
        float* pass = reinterpret_cast<float*>(m);
        eye_rows(pass, sky_projection(eyes[0]), 5, 13);
        eye_rows(pass, sky_projection(eyes[1]), 106, 110);
        if (so.jitter) {
            const float j = 0.02f * static_cast<float>((frame % 8) - 3.5f) / 3.5f;  // (about half a pixel)
            for (const int row : {13, 14, 110, 111}) pass[row * 4 + 2] += j;
        }
        float* g = reinterpret_cast<float*>(m + kPassBytes);
        if (gridFor) {
            gridNow = sky_grid_for(*gridFor, gridW, kGridH, 2.0);
            for (int c = 0; c < 3; ++c)
                g[c] = static_cast<float>(gridNow.origin[c]), g[8 + c] = static_cast<float>(gridNow.dx[c]),
                g[12 + c] = static_cast<float>(gridNow.dy[c]);
        }
        // (the sky: two triangles of directions across both eyes' frustums)
        const float verts[kVerts * 3] = {-3, -3, 1, 3, -3, 1, -3, 3, 1, 3, -3, 1, 3, 3, 1, -3, 3, 1};
        std::memcpy(m + kPassBytes + kGridBytes, verts, sizeof(verts));
        cb->Unmap(0, nullptr);
    };
    fill(gridEye, 0);
    ComPtr<ID3D12DescriptorHeap> heap, rtvs, cpuHeap;
    {
        const D3D12_DESCRIPTOR_HEAP_DESC ch{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
        r.device->CreateDescriptorHeap(&ch, IID_PPV_ARGS(&cpuHeap));
    }
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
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
    r.device->CreateUnorderedAccessView(map.Get(), nullptr, &uv, cpuHeap->GetCPUDescriptorHandleForHeapStart());
    at.ptr += inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    ComPtr<ID3D12Resource> other;  // (otherTexture: a screen-size texture of its own, not the grid's)
    if (so.otherTexture || so.mixed) {
        D3D12_RESOURCE_DESC od = map->GetDesc();
        od.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                          nullptr, IID_PPV_ARGS(&other));
    }
    r.device->CreateShaderResourceView(so.otherTexture ? other.Get() : map.Get(), &sv, at);
    if (so.mixed) {
        at.ptr += inc;
        r.device->CreateShaderResourceView(other.Get(), &sv, at);  // (the second sky's: heap slot 2)
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateRenderTargetView(colour.Get(), nullptr, rtv);
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = heap->GetGPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu1{gpu0.ptr + inc};
    bool skipGrid = false;
    auto record = [&] {
        ID3D12GraphicsCommandList* l = r.list.Get();
        r.allocator->Reset();
        l->Reset(r.allocator.Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heap.Get()};
        l->SetDescriptorHeaps(1, hs);
        if (gridEye && !skipGrid) {
            l->SetPipelineState(grid.Get());
            l->SetComputeRootSignature(gRoot.Get());
            l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + kPassBytes);
            if (so.bufferMap)
                l->SetComputeRootUnorderedAccessView(1, mapBuffer->GetGPUVirtualAddress());
            else
                l->SetComputeRootDescriptorTable(1, gpu0);
            l->Dispatch((gridW + 7) / 8, (kGridH + 7) / 8, 1);
            if (so.paraboloid) {  // (its other map: the same shader, other constants, its switch row on)
                l->SetComputeRootConstantBufferView(0, paraCb->GetGPUVirtualAddress());
                l->Dispatch(1, 1, 1);
            }
            if (so.second) {  // (the map cleared, then the game's second dispatch with the arguments it set before ours)
                const float zero[4] = {};
                l->ClearUnorderedAccessViewFloat(gpu0, cpuHeap->GetCPUDescriptorHandleForHeapStart(), map.Get(), zero,
                                                 0, nullptr);
                D3D12_RESOURCE_BARRIER u{};
                u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                u.UAV.pResource = map.Get();
                l->ResourceBarrier(1, &u);
                l->Dispatch((gridW + 7) / 8, (kGridH + 7) / 8, 1);
            }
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
        if (so.mixed) {
            l->SetPipelineState(sky2.Get());
            l->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{gpu1.ptr + inc});
            l->DrawInstanced(kVerts, 2, 0, 0);
        }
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
    const char* kSize = "d3d12 multiview: sky eye: grid: its rows read, its map's size isn't known";
    const int grid0 = log_count(kGrid), none0 = log_count(kNone);
    mv::set_focus_textures(true);  // (the graphics root CBVs followed, as a game's focus textures have them)
    int frame = 0;
    auto frames_for = [&](double seconds) {  // (the no-grid line after 60 frames read without a grid)
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        const auto most = until + std::chrono::seconds(so.untilRemap || so.gap ? 20 : 0);
        int gapAt =
            -1;  // (gap: the first frame from 150 on with the right eye's row a remap; the grid missing from it)
        auto remapped = [] {
            float h[2][8];
            mv::sky_eye_rows_for_tests(h);
            return h[1][0] != 0.0f;
        };
        for (int f = 0;
             f < 200000 && (f < 80 || std::chrono::steady_clock::now() < until ||
                            (so.untilRemap && std::chrono::steady_clock::now() < most && !remapped()) ||
                            (so.gap && std::chrono::steady_clock::now() < most && (gapAt < 0 || f < gapAt + 50)));
             ++f, ++frame) {
            if (so.jitter) fill(gridNow.w ? gridEye : nullptr, frame);
            if (so.gap && gapAt < 0 && f >= 150 && remapped()) gapAt = f;
            skipGrid = gapAt >= 0 && f < gapAt + 10;
            mv::frame_from(g, 2.0, 0);
            record();
            if (gapAt >= 0 && f < gapAt + 50) {  // (the slots due from gapAt + 3 on were drawn without the grid)
                float h[2][8];
                mv::sky_eye_rows_for_tests(h);
                out.heldWrong = std::max(out.heldWrong, 0) + (h[1][0] != 0.0f && h[0][0] == 0.0f ? 0 : 1);
            }
        }
    };
    frames_for(2.0);
    const int switched = log_count(kGrid);
    if (so.gridAfter) {
        gridEye = so.gridAfter;
        fill(gridEye, frame);
        frames_for(2.0);
    }
    out.linesAfter = log_count(kGrid) - switched;
    out.lines = log_count(kGrid) - grid0;
    out.pixels = read_slice(r, colour.Get(), 0);
    if (so.live) {
        uint64_t ours = 0, upload = 0;
        mv::live_ahead_counts(out.ahead, out.inPlace, ours, upload);
        mv::set_live_patch_ahead(false);
        mv::set_live_constants({});
        mv::set_eye_region(1, 1);
        mv::frame_from(g, 2.0, 0);
        mv::live_eyes_settle(30);
        mv::live_eyes_for_tests(false);
    }
    mv::set_focus_textures(false);
    if (so.second) {  // (every texel the game's own second dispatch wrote, as its arguments say)
        UINT w = 0, h = 0;
        const std::vector<uint8_t> bytes = read_sub0(r, map.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 16, w, h);
        out.mapWrong = bytes.size() >= size_t(gridW) * kGridH * 16 ? 0 : -1;
        for (UINT y = 0; y < kGridH && out.mapWrong >= 0; ++y)
            for (UINT x = 0; x < gridW; ++x) {
                float t[4];
                std::memcpy(t, &bytes[(size_t(y) * w + x) * 16], sizeof(t));
                double ray[3], n = 0;
                for (int c = 0; c < 3; ++c) ray[c] = gridNow.origin[c] + x * gridNow.dx[c] + y * gridNow.dy[c];
                for (const double v : ray) n += v * v;
                bool good = std::fabs(t[3] - 1.0f) < 1e-5f;
                for (int c = 0; c < 3; ++c) good = good && std::fabs(t[c] - (ray[c] / std::sqrt(n) * 0.5 + 0.5)) < 1e-4;
                out.mapWrong += good ? 0 : 1;
            }
    }
    if (log_count(kSize) > 0 && so.bufferMap) out.line = log_last_here(kSize);
    if (so.bufferMap) {
        out.found = log_count("d3d12 multiview: sky eye: pipeline ") > found0;
        return out;
    }
    out.line = log_count(kGrid) > grid0 ? log_last_here(kGrid) : log_count(kNone) > none0 ? log_last_here(kNone) : "";
    out.found = log_count("d3d12 multiview: sky eye: pipeline ") > found0;
    return out;
}

// ACE's sky as its log shows it: one writer pipeline dispatched three times a frame count (two grids of rays with
// their own rows, 12x10 groups for a 91x73 map, and a paraboloid at 8x8 for 64x64), each with four outputs in a table
// (two 3D, two 2D), a set of them per frame in flight; the sky reading one grid's two 2D maps by the indices in its
// pass row 89 (skyInscatterMapIndex, skyOutscatterMapIndex).
constexpr char kAceGridCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 pos; float p1; float3 gridDx; float p2; float3 dy; uint n;
                           float4 r4; float4 para; };
RWTexture3D<float4> inScatter : register(u0);
RWTexture2D<float4> inScatterSky : register(u1);
RWTexture3D<float4> outScatter : register(u2);
RWTexture2D<float4> outScatterSky : register(u3);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    float3 ray;
    if (para.x != 0) {
        const float2 q = float2(id.xy) / para.y - 1;
        ray = float3(q.x, 0.5 - dot(q, q) * 0.5, q.y);
    } else {
        ray = origin + float(id.x) * gridDx + float(id.y) * dy;
    }
    const float3 d = normalize(ray);
    inScatterSky[id.xy] = float4(d * 0.5 + 0.5, 1);
    outScatterSky[id.xy] = float4(d * 0.25 + 0.5, 1);
    inScatter[uint3(id.xy & 15, 0)] = float4(d, 1);
    outScatter[uint3(id.xy & 15, 1)] = float4(d, 1);
})";
constexpr char kAceSkyPs[] = R"(
cbuffer Pass : register(b1) { float4 pad[89]; uint4 idx; };
Texture2D<float4> maps[] : register(t0, space1);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, nointerpolation uint vp : SV_ViewportArrayIndex, float3 dir : TEXCOORD2,
            float2 uv : TEXCOORD0) : SV_Target {
    return maps[NonUniformResourceIndex(idx.x)].Sample(s, uv) +
           maps[NonUniformResourceIndex(idx.y)].Sample(s, uv) * 0.5 + float4(dir * 0, 0);
})";
constexpr UINT kAceMapW = 91, kAceMapH = 73, kAceParaW = 64, kAceDispatches = 3, kAceVol = 16;
// ACE's upscaling: each eye's 2D map read and written twice as large into a map of its own (its pass per eye).
constexpr char kAceUpCs[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
SamplerState s : register(s0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
    dst[id] = src.SampleLevel(s, (float2(id) + 0.5) / float2(182, 146), 0);
})";
constexpr UINT kAceUpW = 182, kAceUpH = 146;

struct AceOpts {
    UINT reads = 0;                   // the grid whose maps the sky reads
    bool alternate = false;           // the sky reads grid 0's maps one frame, grid 1's the next
    bool stall = false;               // no sky drawn for 4 s once (a loading screen), then the sky again
    UINT sets = 3;                    // sets of outputs in flight
    int second = -1;                  // a second sky pipeline reading this grid's maps (its own pass rows)
    bool flip = false;                // the two sky pipelines' order swapped every frame
    int missAt = -1;                  // from this frame the sky's textures not told for 10 frame counts
    double turnFrom = 0, turnTo = 0;  // the head turning (degrees a second at 90 Hz), from one rate to the other
    int lag = 0;        // the sky reads the grid of 0 this frame count, 1 the one before, 2 switching every 20 frames
    int switchAt = -1;  // the sky reads grid 0 before this frame, grid 1 from it
    int upscale = 0;    // ACE's per-eye upscale: 1 each grid's map, 2 the left eye's only; the sky reads that one's
    bool fixOff = false;  // the sky eye fix's key off live for the run
    UINT upReads = 0;     // (upscale) the eye whose upscaled map the sky reads, for both eyes
    bool rightReadable = true;  // (upscale 1) the other eye's upscaled map in a pixel shader's read state at the sky
    int remakeAt = -1;  // (upscale) from this frame the upscaled maps made again (their views in the same slots)
    bool own = false;   // the own map's key on live for the run
    int ownOffAt = -1, ownOnAt = -1;  // (own) the key off live from this frame, on again from that one
    bool otherList = false;           // the grids and upscales on a list of their own, submitted before the sky's
    // (the own map's guards; upscale 1)
    bool twoMaps = false;     // two sky maps per eye (the sky's idx.x and idx.y), each upscaled per eye, as ACE's
    int plant = 0;            // a view of each right eye's map planted at a lower index: 1 another swizzle, 2 the same
                              // view written before the map counts as made (an earlier texture at its address)
    int releaseRightAt = -1;  // from this frame the right eye's maps released (not upscaled any more), slots unwritten
    int rightUavAt = -1;      // from this frame the right eye's maps left in UNORDERED_ACCESS at the sky
    int switches = 0;         // settings switched live this many times (maps made again, views in another block)
    int lateViews = 0;        // (switches) the right eye's views written this many frames after each switch
    int inFlightAt = -1;      // this frame recorded, the right eye's maps released, then (control) not run
    bool inFlightRun = true;  // (inFlightAt) the recorded frame run after the release
    UINT lower = 0;           // the sky's bindless range's first register
    bool oneRightView = false;
    bool reuseWriter = false;    // (transOnWriter) the writers' list run once moving the maps there and back, reset,
                                 // recorded again with the move, and submitted after the sky's (its order not known)
    bool transOnWriter = false;  // (otherList) the maps made readable at the end of the writers' list, not the sky's
    bool otherQueue = false;     // (otherList) the writers' list on another direct queue, a fence before the sky's
    int raceAt = -1;             // this frame the pairs let go between its rows and their copies (the tests' hook)
    bool copyCpu = false;        // the right maps' views copied from a CPU heap made with no stamps
    int aliasAt =
        -1;  // this frame an aliasing barrier naming no resource (any) on the sky's list  // (twoMaps) the right eye's second map has no view in the sky's range
};
struct AceRun {
    float rows[2][8] = {};  // the twins' rows at the end
    std::vector<float> pixels;  // the eyes' target, slice 0, as drawn last
    int pairs = 0;              // the own map's pairs in force at the end
    uint64_t scans = 0;         // the own map's heap scans in the run
    int frames = 0;             // frames drawn
    bool rowsAfterRelease = false;  // (inFlightAt) a slot's rows still held a pair after the release
    bool rowsAfterRace = false;     // (raceAt) a slot's rows held a pair after that frame
    bool found = false;
    int missDropped = 0;          // (missAt) frames in the 30 after it whose right eye's row was the game's read
    bool remappedBefore = false;  // (missAt) the right eye remapped the frame before it
};
// Frames of ACE's shape: grid 0 made for `grid0`, grid 1 for `grid1`, the eyes `eyes`; the sky reads grid 0's maps
// (or alternates). At least 120 frames and 3 s.
AceRun sky_ace_run(Run& r, const SkyEyeSpec (&eyes)[2], const SkyEyeSpec& grid0, const SkyEyeSpec& grid1,
                   const AceOpts& ao = {}) {
    AceRun out;
    std::string err;
    const auto cs = dxil::compile_hlsl(kAceGridCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
    const auto vs = dxil::compile_hlsl(kSkyVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
    std::string skyPs = kAceSkyPs;
    if (ao.lower)  // (the range from another register: the shader's array there)
        skyPs.replace(skyPs.find("register(t0, space1)"), 20, "register(t" + std::to_string(ao.lower) + ", space1)");
    const auto ps = dxil::compile_hlsl(skyPs.c_str(), {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    if (cs.empty() || vs.empty() || ps.empty()) {
        std::printf("     sky ace: compile failed: %s\n", err.c_str());
        return out;
    }
    const D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0},
        srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, ao.lower, 1, 0};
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
    ComPtr<ID3D12PipelineState> grid, sky, sky2;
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
        if (ao.second >= 0) r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&sky2));  // (a pipeline of its own)
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    {
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((!mv::sky_eye_known_for_tests(sky.Get()) || (sky2 && !mv::sky_eye_known_for_tests(sky2.Get())) ||
                !mv::sky_eye_grid_known_for_tests(grid.Get())) &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    out.found = mv::sky_eye_known_for_tests(sky.Get());
    // The outputs: per set and dispatch two 3D volumes and two 2D maps (91x73 for the rays, 64x64 the paraboloid).
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const UINT kAceSets = ao.sets, kOut = kAceSets * kAceDispatches;
    std::vector<std::array<ComPtr<ID3D12Resource>, 2>> vol(kOut), flat(kOut);
    for (UINT k = 0; k < kOut; ++k) {
        const bool rays = k % kAceDispatches < 2;
        D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                               0,
                               rays ? kAceMapW : kAceParaW,
                               rays ? kAceMapH : kAceParaW,
                               1,
                               1,
                               DXGI_FORMAT_R32G32B32A32_FLOAT,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        for (auto& t : flat[k])
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              nullptr, IID_PPV_ARGS(&t));
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D, td.Width = td.Height = kAceVol, td.DepthOrArraySize = 2;
        for (auto& t : vol[k])
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              nullptr, IID_PPV_ARGS(&t));
    }
    ComPtr<ID3D12Resource> colour, cb;
    {
        D3D12_RESOURCE_DESC td = flat[0][0]->GetDesc();
        td.Width = kAtlasW, td.Height = kEye, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&colour));
    }
    constexpr UINT kPassBytes = 128 * 16, kGridBytes = 256, kVerts = 6;
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 2 * kPassBytes + kAceDispatches * kGridBytes + kVerts * 12,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    uint8_t* m = nullptr;
    cb->Map(0, nullptr, reinterpret_cast<void**>(&m));
    std::memset(m, 0, static_cast<size_t>(bd.Width));
    float* pass = reinterpret_cast<float*>(m);
    // The head's pose: the eyes' view rows and the grids' rays turned by `yaw` degrees about the vertical.
    auto turn = [](double (&v)[3], double yaw) {
        const double c = std::cos(yaw * 3.14159265358979 / 180), s = std::sin(yaw * 3.14159265358979 / 180);
        const double x = v[0], z = v[2];
        v[0] = c * x + s * z, v[2] = -s * x + c * z;
    };
    auto pose = [&](double yaw) {
        for (float* pb : {pass, pass + kPassBytes / 4}) {  // (the second sky's pass rows: the same eyes)
            for (int e = 0; e < 2; ++e) {
                mv::SkyEyeProjection pr = sky_projection(eyes[e]);
                for (auto& row : pr.view) turn(row, yaw);
                eye_rows(pb, pr, e ? 106 : 5, e ? 110 : 13);
            }
        }
        for (UINT d = 0; d < kAceDispatches; ++d) {
            float* g = reinterpret_cast<float*>(m + 2 * kPassBytes + d * kGridBytes);
            if (d < 2) {
                mv::SkyGrid gr = sky_grid_for(d == 0 ? grid0 : grid1, kAceMapW, kAceMapH, 2.0);
                turn(gr.origin, yaw), turn(gr.dx, yaw), turn(gr.dy, yaw);
                for (int c = 0; c < 3; ++c)
                    g[c] = static_cast<float>(gr.origin[c]), g[8 + c] = static_cast<float>(gr.dx[c]),
                    g[12 + c] = static_cast<float>(gr.dy[c]);
            } else {
                g[0] = 7, g[8] = 0.5f, g[13] = 0.25f, g[20] = 1, g[21] = 32;  // (row 5.x on: its paraboloid)
            }
        }
    };
    pose(0);
    const float verts[kVerts * 3] = {-3, -3, 1, 3, -3, 1, -3, 3, 1, 3, -3, 1, 3, 3, 1, -3, 3, 1};
    std::memcpy(m + 2 * kPassBytes + kAceDispatches * kGridBytes, verts, sizeof(verts));
    // Descriptors: each set and dispatch's four UAVs (its table), then each one's two 2D maps as SRVs (the sky's).
    ComPtr<ID3D12DescriptorHeap> heap, rtvs, cpuHeap;
    // (the upscales: per set and eye a 182x146 map; its table (the grid's map as SRV, its own as UAV) after the
    // sky's views, then its own SRV for the sky, after those)
    // (per map and per set and eye a table; then the sky's views of them in three blocks, a settings switch moving to
    // the next, as ACE's new indices each time)
    const UINT kUp = ao.upscale ? kAceSets * 2 : 0, kMaps = ao.twoMaps ? 2u : 1u, upTables = kOut * 6,
               upSrvs = upTables + kMaps * kUp * 2, kBlocks = 3;
    UINT block = 0;
    auto up_srv = [&](UINT b, UINT map, UINT u) { return upSrvs + (b * kMaps + map) * kUp + u; };
    std::vector<ComPtr<ID3D12Resource>> upMaps(kUp * kMaps);  // (map * kUp + set * 2 + eye)
    // (the second map in another format, as ACE's two: its versions told apart from the first's)
    auto up_format = [&](UINT map) { return map ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT; };
    auto make_up = [&] {
        for (size_t i = 0; i < upMaps.size(); ++i) {
            auto& t = upMaps[i];
            D3D12_RESOURCE_DESC td = flat[0][0]->GetDesc();
            td.Width = kAceUpW, td.Height = kAceUpH, td.Format = up_format(kUp ? UINT(i / kUp) : 0);
            ComPtr<ID3D12Resource> made;  // (the new one made before the old goes: another address)
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              nullptr, IID_PPV_ARGS(&made));
            t = made;
        }
    };
    make_up();
    ComPtr<ID3D12RootSignature> uRoot;
    ComPtr<ID3D12PipelineState> upPso;
    if (kUp) {
        const D3D12_DESCRIPTOR_RANGE ur[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                              {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER up0{};
        up0.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        up0.DescriptorTable = {2, ur};
        D3D12_STATIC_SAMPLER_DESC us = smp;
        us.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        const auto uBlob = serialize({1, &up0, 1, &us, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        r.device->CreateRootSignature(0, uBlob.data(), uBlob.size(), IID_PPV_ARGS(&uRoot));
        const auto ucs = dxil::compile_hlsl(kAceUpCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = uRoot.Get();
        d.CS = {ucs.data(), ucs.size()};
        r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&upPso));
    }
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                        kOut * 6 + kMaps * kUp * 2 + kBlocks * kMaps * kUp,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = heap->GetGPUDescriptorHandleForHeapStart();
    for (UINT k = 0; k < kOut; ++k) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u3{}, u2{};
        u3.Format = u2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        u3.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D, u3.Texture3D.WSize = UINT(-1);
        u2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ID3D12Resource* order[4] = {vol[k][0].Get(), flat[k][0].Get(), vol[k][1].Get(), flat[k][1].Get()};
        for (int i = 0; i < 4; ++i)
            r.device->CreateUnorderedAccessView(order[i], nullptr, i & 1 ? &u2 : &u3,
                                                D3D12_CPU_DESCRIPTOR_HANDLE{cpu0.ptr + (k * 4 + i) * inc});
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        for (int i = 0; i < 2; ++i)
            r.device->CreateShaderResourceView(flat[k][i].Get(), &sv,
                                               D3D12_CPU_DESCRIPTOR_HANDLE{cpu0.ptr + (kOut * 4 + k * 2 + i) * inc});
    }
    auto sky_view = [&](ID3D12Resource* res, UINT slot, UINT swizzle) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = res ? res->GetDesc().Format : DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = swizzle;
        sv.Texture2D.MipLevels = 1;
        r.device->CreateShaderResourceView(res, &sv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0.ptr + slot * inc});
    };
    // (the upscales' tables, and the sky's views in `b`; `rightToo` false: the right eye's sky views not yet written)
    auto up_views = [&](UINT b, bool rightToo) {
        for (UINT map = 0; map < kMaps; ++map)
            for (UINT u = 0; u < kUp; ++u) {  // (u = set * 2 + eye)
                D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.Format = up_format(map);
                uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                const UINT k = (u / 2) * kAceDispatches + u % 2;  // (that set's grid dispatch of that eye)
                ID3D12Resource* res = upMaps[map * kUp + u].Get();
                if (!res) continue;
                const UINT tab = upTables + (map * kUp + u) * 2;
                sky_view(flat[k][map].Get(), tab, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                r.device->CreateUnorderedAccessView(res, nullptr, &uv,
                                                    D3D12_CPU_DESCRIPTOR_HANDLE{cpu0.ptr + (tab + 1) * inc});
                if ((rightToo || u % 2 == 0) && !(ao.oneRightView && u % 2 == 1 && map == 1))
                    sky_view(res, up_srv(b, map, u), D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            }
    };
    auto right_views = [&](UINT b) {
        for (UINT map = 0; map < kMaps; ++map)
            for (UINT u = 1; u < kUp; u += 2)
                if (upMaps[map * kUp + u])
                    sky_view(upMaps[map * kUp + u].Get(), up_srv(b, map, u), D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    };
    up_views(0, true);
    if (ao.plant &&
        kUp) {  // (a view of each right eye's map at a lower index of the sky's range: the flat maps' slots)
        for (UINT set = 0; set < kAceSets; ++set)
            for (UINT map = 0; map < kMaps; ++map)
                sky_view(upMaps[map * kUp + set * 2 + 1].Get(), kOut * 4 + set * kMaps + map,
                         ao.plant == 1 ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3)
                                       : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        if (ao.plant == 2) {  // (then the maps count as made after it, and their own views are written again)
            for (UINT u = 1; u < kUp; u += 2)
                for (UINT map = 0; map < kMaps; ++map) mv::sky_made_now_for_tests(upMaps[map * kUp + u].Get());
            up_views(0, true);
        }
    }
    if (ao.copyCpu && kUp) {  // (the right maps' sky views copied in from a CPU heap made with no stamps)
        mv::view_ages_for_tests(0);
        const D3D12_DESCRIPTOR_HEAP_DESC cd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kUp * kMaps};
        r.device->CreateDescriptorHeap(&cd, IID_PPV_ARGS(&cpuHeap));
        mv::view_ages_for_tests(1);
        const D3D12_CPU_DESCRIPTOR_HANDLE c0 = cpuHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT map = 0; map < kMaps; ++map)
            for (UINT u = 1; u < kUp; u += 2) {
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.Format = up_format(map);
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                const D3D12_CPU_DESCRIPTOR_HANDLE at{c0.ptr + (map * kUp + u) * inc};
                r.device->CreateShaderResourceView(upMaps[map * kUp + u].Get(), &sv, at);
                r.device->CopyDescriptorsSimple(1, D3D12_CPU_DESCRIPTOR_HANDLE{cpu0.ptr + up_srv(0, map, u) * inc}, at,
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE srvs{gpu0.ptr + kOut * 4 * inc};
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateRenderTargetView(colour.Get(), nullptr, rtv);
    ComPtr<ID3D12CommandAllocator> alloc2, alloc3, alloc4;
    ComPtr<ID3D12GraphicsCommandList> list4;
    if (ao.reuseWriter) {
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc3));
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc4));
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc4.Get(), nullptr, IID_PPV_ARGS(&list4));
        list4->Close();
    }
    ComPtr<ID3D12GraphicsCommandList> list2;
    ComPtr<ID3D12CommandQueue> queue2;
    ComPtr<ID3D12Fence> fence2;
    uint64_t fence2Value = 0;
    if (ao.otherQueue) {
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        r.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue2));
        r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence2));
    }
    if (ao.otherList) {
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2));
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr, IID_PPV_ARGS(&list2));
        list2->Close();
    }
    auto record = [&](int frame) {
        const UINT set = static_cast<UINT>(frame) % kAceSets;
        const UINT reads = ao.alternate       ? static_cast<UINT>(frame) % 2
                           : ao.switchAt >= 0 ? (frame >= ao.switchAt ? 1u : 0u)
                                              : ao.reads;  // (the grid the sky reads)
        const int lagNow = frame < 1 ? 0 : ao.lag == 2 ? (frame / 20) % 2 : ao.lag;
        const UINT readSet =
            static_cast<UINT>(frame - lagNow) % kAceSets;  // (its frame count's set, or the one before)
        const UINT k = readSet * kAceDispatches + reads;
        const UINT upRead = readSet * 2 + ao.upReads;  // (that eye's upscaled map, for both eyes)
        const UINT base = kOut * 4 + ao.lower * 0;     // (the range's first descriptor: the table's start)
        const uint32_t idx[2] = {ao.upscale ? up_srv(block, 0, upRead) - base : k * 2,
                                 ao.upscale ? up_srv(block, kMaps - 1, upRead) - base : k * 2 + 1};
        std::memcpy(m + 89 * 16, idx, sizeof(idx));  // (the queue is idle: the last frame waited for)
        const UINT k2 = ao.second >= 0 ? readSet * kAceDispatches + static_cast<UINT>(ao.second) : k;
        const uint32_t idx2[2] = {k2 * 2, k2 * 2 + 1};
        std::memcpy(m + kPassBytes + 89 * 16, idx2, sizeof(idx2));
        ID3D12GraphicsCommandList* l = ao.otherList ? list2.Get() : r.list.Get();
        (ao.otherList ? alloc2 : r.allocator)->Reset();
        l->Reset((ao.otherList ? alloc2 : r.allocator).Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heap.Get()};
        l->SetDescriptorHeaps(1, hs);
        l->SetPipelineState(grid.Get());
        l->SetComputeRootSignature(gRoot.Get());
        for (UINT d = 0; d < kAceDispatches; ++d) {
            l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 2 * kPassBytes + d * kGridBytes);
            l->SetComputeRootDescriptorTable(
                1, D3D12_GPU_DESCRIPTOR_HANDLE{gpu0.ptr + (set * kAceDispatches + d) * 4 * inc});
            if (d < 2)
                l->Dispatch((kAceMapW + 7) / 8, (kAceMapH + 7) / 8, 1);
            else
                l->Dispatch(kAceParaW / 8, kAceParaW / 8, 1);
        }
        if (kUp) {  // (each eye's upscale of its own grid's map; the left eye's only for upscale 2)
            l->SetPipelineState(upPso.Get());
            l->SetComputeRootSignature(uRoot.Get());
            for (UINT e = 0; e < (ao.upscale == 2 ? 1u : 2u); ++e)
                for (UINT map = 0; map < kMaps; ++map) {
                    const UINT u = set * 2 + e, gk = set * kAceDispatches + e;
                    if (!upMaps[map * kUp + u]) continue;  // (released: not upscaled any more)
                    if (e == 1 && ao.inFlightAt >= 0 && frame >= ao.inFlightAt) continue;  // (no longer the game's)
                    D3D12_RESOURCE_BARRIER t{};
                    t.Transition = {flat[gk][map].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                    l->ResourceBarrier(1, &t);
                    l->SetComputeRootDescriptorTable(
                        0, D3D12_GPU_DESCRIPTOR_HANDLE{gpu0.ptr + (upTables + (map * kUp + u) * 2) * inc});
                    l->Dispatch((kAceUpW + 7) / 8, (kAceUpH + 7) / 8, 1);
                    std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
                    l->ResourceBarrier(1, &t);
                }
        }
        D3D12_RESOURCE_BARRIER b[4] = {};
        // (the upscaled maps: the read ones, and the other eye's beside them where readable at the sky too)
        UINT nb = 0;
        if (kUp) {
            const bool other = ao.upscale == 1 && ao.rightReadable && (ao.rightUavAt < 0 || frame < ao.rightUavAt) &&
                               (ao.inFlightAt < 0 || frame < ao.inFlightAt);
            for (UINT map = 0; map < kMaps; ++map) {
                b[nb++].Transition = {upMaps[map * kUp + upRead].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                if (ID3D12Resource* o = upMaps[map * kUp + readSet * 2 + (1 - ao.upReads)].Get(); other && o)
                    b[nb++].Transition = {o, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            }
        } else {
            nb = k2 != k ? 4 : 2;
            for (UINT i = 0; i < nb; ++i)
                b[i].Transition = {flat[i < 2 ? k : k2][i & 1].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        }
        // (transOnWriter: the other eye's maps made readable on the writers' list, the read ones on the sky's)
        D3D12_RESOURCE_BARRIER mine[4], theirs[4];
        UINT nMine = 0, nTheirs = 0;
        for (UINT i = 0; i < nb; ++i)
            (ao.transOnWriter && kUp && b[i].Transition.pResource != upMaps[0 * kUp + upRead].Get() &&
                     (kMaps < 2 || b[i].Transition.pResource != upMaps[1 * kUp + upRead].Get())
                 ? theirs[nTheirs++]
                 : mine[nMine++]) = b[i];
        ID3D12GraphicsCommandList* again = nullptr;  // (reuseWriter: its second recording, submitted after the sky's)
        if (ao.otherList) {  // (the writers' list submitted first; the sky's list its own)
            if (nTheirs) l->ResourceBarrier(nTheirs, theirs);
            if (ao.reuseWriter && nTheirs) {  // (this recording moves them back: its next one moves them for the sky)
                D3D12_RESOURCE_BARRIER back[4];
                std::memcpy(back, theirs, sizeof(back));
                for (UINT i = 0; i < nTheirs; ++i)
                    std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
                l->ResourceBarrier(nTheirs, back);
            }
            l->Close();
            ID3D12CommandList* w[] = {l};
            if (ao.otherQueue) {  // (on another direct queue, the sky's queue waiting for it)
                queue2->ExecuteCommandLists(1, w);
                queue2->Signal(fence2.Get(), ++fence2Value);
                r.queue->Wait(fence2.Get(), fence2Value);
            } else {
                r.queue->ExecuteCommandLists(1, w);
            }
            if (ao.reuseWriter && nTheirs) {  // (the same list reset and recorded again with the move, not yet run)
                alloc3->Reset();
                l->Reset(alloc3.Get(), nullptr);
                l->ResourceBarrier(nTheirs, theirs);
                l->Close();
                again = l;
            }
            l = r.list.Get();
            r.allocator->Reset();
            l->Reset(r.allocator.Get(), nullptr);
            l->SetDescriptorHeaps(1, hs);
        }
        if (nMine) l->ResourceBarrier(nMine, mine);
        if (frame == ao.aliasAt && kUp) {  // (an aliasing barrier naming none: any placed resource's memory another's;
            D3D12_RESOURCE_BARRIER al{};   // one naming a committed texture is an error of the layer's)
            al.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            l->ResourceBarrier(1, &al);
        }
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VERTEX_BUFFER_VIEW vbv{cb->GetGPUVirtualAddress() + 2 * kPassBytes + kAceDispatches * kGridBytes,
                                           kVerts * 12, 12};
        l->IASetVertexBuffers(0, 1, &vbv);
        l->SetGraphicsRootSignature(sRoot.Get());
        l->SetGraphicsRootDescriptorTable(1, srvs);
        const D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                     {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        const D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        l->RSSetViewports(2, v);
        l->RSSetScissorRects(2, sc);
        auto draw = [&](int which) {
            l->SetPipelineState(which ? sky2.Get() : sky.Get());
            l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + (which ? kPassBytes : 0));
            l->DrawInstanced(kVerts, 2, 0, 0);
        };
        const bool swapOrder = sky2 && ao.flip && frame % 2;
        draw(swapOrder ? 1 : 0);
        if (sky2) draw(swapOrder ? 0 : 1);
        if (again) {  // (reuseWriter: the sky's list puts back only its own; a list after the writers' second the rest)
            for (UINT i = 0; i < nMine; ++i) std::swap(mine[i].Transition.StateBefore, mine[i].Transition.StateAfter);
            if (nMine) l->ResourceBarrier(nMine, mine);
        } else {
            for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
            l->ResourceBarrier(nb, b);
        }
        l->Close();
        if (frame == ao.inFlightAt) {  // (recorded; the right eye's maps released before it runs, or it never runs)
            for (UINT map = 0; map < kMaps; ++map)
                for (UINT u = 1; u < kUp; u += 2) upMaps[map * kUp + u].Reset();
            out.rowsAfterRelease = mv::sky_own_rows_hold_pairs_for_tests();
            if (!ao.inFlightRun) return;
        }
        ID3D12CommandList* ls[] = {l};
        r.queue->ExecuteCommandLists(1, ls);
        if (again) {  // (the writers' second recording after the sky's, then the maps moved back)
            ID3D12CommandList* a2[] = {again};
            r.queue->ExecuteCommandLists(1, a2);
            alloc4->Reset();
            list4->Reset(alloc4.Get(), nullptr);
            for (UINT i = 0; i < nTheirs; ++i)
                std::swap(theirs[i].Transition.StateBefore, theirs[i].Transition.StateAfter);
            list4->ResourceBarrier(nTheirs, theirs);
            list4->Close();
            ID3D12CommandList* a4[] = {list4.Get()};
            r.queue->ExecuteCommandLists(1, a4);
        }
        r.wait();
    };
    mv::Geometry g;
    g.box = 0.5;
    mv::set_focus_textures(true);
    if (ao.fixOff) mv::set_sky_eye_fix(false);
    (void)mv::sky_own_pairs_for_tests(true);  // (a run's own textures: no pair of another run's)
    if (ao.own) mv::set_sky_own_map(true);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    double yaw = 0;
    const uint64_t scans0 = mv::sky_own_scans_for_tests();
    const int lastSwitch = ao.switches ? 150 + (ao.switches - 1) * 120 + ao.lateViews + 200 : 0;
    for (int f = 0; f < 200000 && (f < 120 || f < ao.missAt + 40 || f < ao.switchAt + 120 || f < ao.ownOnAt + 150 ||
                                   f < lastSwitch || f < ao.releaseRightAt + 60 || f < ao.rightUavAt + 60 ||
                                   f < ao.inFlightAt + 30 || std::chrono::steady_clock::now() < until);
         ++f) {
        if (ao.stall && f == 150) {  // (a loading screen: frames go on, no sky drawn, then the sky again)
            const auto back = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            while (std::chrono::steady_clock::now() < back) {
                mv::frame_from(g, 2.0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (ao.turnFrom != 0 || ao.turnTo != 0) {  // (a turn ramping from one rate to the other over 400 frames)
            const double rate = ao.turnFrom + (ao.turnTo - ao.turnFrom) * std::min(1.0, f / 400.0);
            yaw += rate / 90.0;
            pose(yaw);
        }
        if (f == ao.missAt) {
            float h[2][8];
            mv::sky_eye_rows_for_tests(h);
            out.remappedBefore = h[1][0] != 0.0f;
            mv::sky_eye_miss_for_tests(10);
        }
        if (f == ao.ownOffAt)  // (off live, its pairs let go meanwhile)
            mv::set_sky_own_map(false), (void)mv::sky_own_pairs_for_tests(true);
        if (f == ao.ownOnAt) mv::set_sky_own_map(true);
        if (f == ao.remakeAt && kUp) {  // (a settings change: the queue idle, the maps made again, views rewritten)
            make_up();
            up_views(block, true);
        }
        for (int s = 0; s < ao.switches && kUp;
             ++s) {  // (a live switch: maps made again, their views in the next block)
            const int at = 150 + s * 120;
            if (f == at) make_up(), block = (block + 1) % kBlocks, up_views(block, ao.lateViews == 0);
            if (ao.lateViews && f == at + ao.lateViews) right_views(block);
        }
        if (f == ao.releaseRightAt && kUp)  // (the right eye's maps released, their slots left as they were)
            for (UINT map = 0; map < kMaps; ++map)
                for (UINT u = 1; u < kUp; u += 2) upMaps[map * kUp + u].Reset();
        if (f == ao.raceAt) mv::sky_rows_hook_for_tests(1);  // (the pairs let go between this frame's rows and copies)
        mv::frame_from(g, 2.0, 0);
        if (f == ao.raceAt) out.rowsAfterRace = mv::sky_own_rows_hold_pairs_for_tests();
        record(f);
        ++out.frames;
        if (ao.missAt >= 0 && f >= ao.missAt && f < ao.missAt + 30) {
            float h[2][8];
            mv::sky_eye_rows_for_tests(h);
            out.missDropped += h[1][0] == 0.0f ? 1 : 0;
        }
    }
    mv::set_focus_textures(false);
    cb->Unmap(0, nullptr);
    mv::sky_eye_rows_for_tests(out.rows);
    if (ao.fixOff) mv::set_sky_eye_fix(true);
    if (ao.own) mv::set_sky_own_map(false);
    out.pixels = read_slice(r, colour.Get(), 0);
    out.pairs = mv::sky_own_pairs_for_tests();
    out.scans = mv::sky_own_scans_for_tests() - scans0;
    return out;
}

}  // namespace

void sky_eye_run_checks(Run& r, const std::function<int(const char*)>& errors) {
    // (three parts: each its own process)
    const bool partA = section("sky-a"), partB = section("sky-b"), partC = section("sky-c"), partD = section("sky-d");
    if (!partA && !partB && !partC && !partD) return;
    mv::set_stages(mv::kStagePost, false);
    const SkyEyeSpec left = sky_fov(55.08, 45.54, 44.55, 44.55), right = sky_fov(45.54, 55.08, 44.55, 44.55);
    const SkyEyeSpec sym = sky_fov(50.31, 50.31, 44.55, 44.55), centre = sky_fov(55.08, 55.08, 44.55, 44.55);
    const SkyEyeSpec uneven[2] = {left, right}, same[2] = {sym, sym};
    if (partA) {
        // ace_multiview_sky_eye_log=0 (the default): no shader read for it, no copy of ours, no "sky eye:" line but the
        // key's own; then on, as the checks below.
        {
            mv::set_sky_eye_log(false);
            const int lines0 = log_count("d3d12 multiview: sky eye: ");
            const uint64_t copies0 = mv::sky_eye_copies_for_tests();
            const SkyRun run = sky_run(r, uneven, &left, kGridW);
            const int lines = log_count("d3d12 multiview: sky eye: ") - lines0;
            const uint64_t copies = mv::sky_eye_copies_for_tests() - copies0;
            const bool ok = !run.found && run.line.empty() && lines == 0 && copies == 0;
            std::printf("d3d12 multiview gate sky eye log off: lines %d, copies of ours %llu, sky found %d -> %s\n",
                        lines, static_cast<unsigned long long>(copies), run.found, ok ? "PASS" : "CHECK");
            check(ok, "sky eye: with ace_multiview_sky_eye_log=0 nothing is read, copied or said");
            const int on0 = log_count("sky eye: measuring on (ace_multiview_sky_eye_log=1)");
            mv::set_sky_eye_log(true);
            const bool said = log_count("sky eye: measuring on (ace_multiview_sky_eye_log=1)") == on0 + 1;
            std::printf("d3d12 multiview gate sky eye log off control: the key on, its line said %d -> %s\n", said,
                        said ? "FAIL as it must" : "CHECK");
            check(said, "sky eye: the key on says so");
        }
        // The grid made for the left eye: its edges the left eye's, the right eye's mirrored, the verdict the left eye's.
        {
            const SkyRun run = sky_run(r, uneven, &left, kGridW);
            double gridE[4] = {}, rightE[4] = {};
            const bool edges = edges_of(run.line, "grid ", gridE) && edges_of(run.line, "right eye ", rightE);
            const bool ok = run.found &&
                            run.line.find("grid: 1 dispatch(es) a frame count, 1 of its rays") != std::string::npos &&
                            run.line.find("it is the left eye's") != std::string::npos && edges &&
                            std::fabs(gridE[0] + 55.08) < 0.3 && std::fabs(gridE[1] - 45.54) < 0.3 &&
                            std::fabs(rightE[0] + 45.54) < 0.05 && std::fabs(rightE[1] - 55.08) < 0.05 &&
                            run.line.find("map 40x32") != std::string::npos;
            std::printf(
                "d3d12 multiview gate sky eye grid left: sky found %d, edges grid %.2f %.2f right eye %.2f %.2f; "
                "line \"%s\" -> %s\n",
                run.found, gridE[0], gridE[1], rightE[0], rightE[1], run.line.c_str(), ok ? "PASS" : "CHECK");
            check(ok, "sky eye: the left eye's grid measured and named on WARP");
        }
        // The sky eye fix asked (this process's first call: as at launch): the left eye's grid gives the right eye a remap
        // and the left eye the game's read. Then the grid's checks as with the log key alone.
        {
            const char* kRows = "d3d12 multiview: sky eye fix: rows: left eye the game's read, right eye remapped";
            const int rows0 = log_count(kRows);
            mv::set_sky_eye_fix(true);
            const SkyRun run = sky_run(r, uneven, &left, kGridW);
            const bool ok = log_count(kRows) == rows0 + 1;
            std::printf("d3d12 multiview gate sky eye fix rows: \"%s\" said %d -> %s\n", kRows,
                        log_count(kRows) - rows0, ok ? "PASS" : "CHECK");
            check(ok, "sky eye fix: the right eye remapped, the left eye the game's read");
            // The grid missing for 10 frames: the rows held (the right eye's remap, the left eye's read) all along.
            SkyOpts gapped;
            gapped.gap = true;
            const SkyRun gap = sky_run(r, uneven, &left, kGridW, gapped);
            std::printf(
                "d3d12 multiview gate sky eye fix held: frames through a missing grid without the rows %d -> %s\n",
                gap.heldWrong, gap.heldWrong == 0 ? "PASS" : "CHECK");
            check(gap.heldWrong == 0, "sky eye fix: the rows held while the grid is missing a few frames");
            // The sky eye fix and patch ahead in the same frames: the grid's constants patched for live eyes, ahead
            // (an upload heap's) or in place: the same picture both ways, the patches gone ahead with the key on. A first
            // run in place warms up (the first live run's last frame differs from the later runs', the same either way).
            {
                const int liveLines0 = log_count("d3d12 multiview: live eyes:");
                SkyOpts inPlace, ahead;
                inPlace.live = 1, ahead.live = 2;
                sky_run(r, uneven, &left, kGridW, inPlace);
                uint64_t a0 = 0, i0 = 0, p0 = 0, u0 = 0;
                mv::live_ahead_counts(a0, i0, p0, u0);
                const SkyRun place = sky_run(r, uneven, &left, kGridW, inPlace);
                const uint64_t placeAhead = place.ahead - a0, placeIn = place.inPlace - i0;
                const SkyRun went = sky_run(r, uneven, &left, kGridW, ahead);
                const uint64_t wentAhead = went.ahead - place.ahead;
                int differ = place.pixels.empty() || place.pixels.size() != went.pixels.size() ? -1 : 0;
                for (size_t k = 0; differ >= 0 && k < place.pixels.size(); ++k)
                    differ += place.pixels[k] != went.pixels[k];
                const int errs = errors("sky eye fix with patch ahead");
                const bool aheadOk = differ == 0 && placeAhead == 0 && placeIn >= 20 && wentAhead >= 20 && errs == 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix with patch ahead: floats that differ %d of %zu; key off: ahead "
                    "%llu, "
                    "in place %llu; key on: ahead %llu; debug errors %d -> %s\n",
                    differ, place.pixels.size(), static_cast<unsigned long long>(placeAhead),
                    static_cast<unsigned long long>(placeIn), static_cast<unsigned long long>(wentAhead), errs,
                    aheadOk ? "PASS" : "CHECK");
                check(aheadOk, "sky eye fix with patch ahead: the picture as with the patches in place");
                if (placeIn < 20 || wentAhead < 20) log_print("d3d12 multiview: live eyes:", liveLines0);
                // Control: a rule on a value the grid reads: the bytes differ (the comparison sees a wrong grid).
                SkyOpts read;
                read.live = 3;
                const SkyRun moved = sky_run(r, uneven, &left, kGridW, read);
                const bool differs = !moved.pixels.empty() && moved.pixels.size() == went.pixels.size() &&
                                     std::memcmp(moved.pixels.data(), went.pixels.data(), went.pixels.size() * 4) != 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix with patch ahead control: a patch the grid reads, the bytes "
                    "differ "
                    "%d -> %s\n",
                    differs ? 1 : 0, differs ? "FAIL as it must" : "CHECK");
                check(differs, "sky eye fix with patch ahead: the control: a patch the grid reads changes the picture");
            }
            // A sample at the eye's UV reading a texture that isn't the grid's map: the sky left as it is, said.
            SkyOpts otherOpts;
            otherOpts.otherTexture = true;
            const char* kOther = "not one made from the grid's map: the game's own sky left as it is";
            const int other0 = log_count(kOther);
            (void)sky_run(r, uneven, &left, kGridW, otherOpts);
            float oh[2][8];
            mv::sky_eye_rows_for_tests(oh);
            const bool refused = log_count(kOther) > other0 && oh[0][0] == 0.0f && oh[1][0] == 0.0f;
            std::printf(
                "d3d12 multiview gate sky eye fix tie: another texture at the eye's UV refused %d, rows %g %g -> "
                "%s\n",
                refused, oh[0][0], oh[1][0], refused ? "PASS" : "CHECK");
            check(refused, "sky eye fix: a sample not on the grid's map leaves the sky alone");
            // The sky by an index (its map's descriptor found from its pass row): tied, the right eye remapped.
            {
                SkyOpts bo;
                bo.bindless = true;
                bo.untilRemap = true;
                const char* kTied = "tied: its samples at the eye's UV read the grid's map";
                const int tied0 = log_count(kTied);
                (void)sky_run(r, uneven, &left, kGridW, bo);
                float bh[2][8];
                mv::sky_eye_rows_for_tests(bh);
                const bool tiedOk = log_count(kTied) > tied0 && bh[1][0] != 0.0f && bh[0][0] == 0.0f;
                std::printf("d3d12 multiview gate sky eye fix bindless: tied said %d, rows %g %g -> %s\n",
                            log_count(kTied) - tied0, bh[0][0], bh[1][0], tiedOk ? "PASS" : "CHECK");
                check(tiedOk, "sky eye fix: a sky sampling its map by an index is tied and remapped");
            }
            // Two sky pipelines, one sampling another texture: that one untied, every row the game's read.
            {
                SkyOpts mo;
                mo.mixed = true;
                const char* kUntied = "untied: the game's own sky for it";
                const int untied0 = log_count(kUntied);
                (void)sky_run(r, uneven, &left, kGridW, mo);
                float mh[2][8];
                mv::sky_eye_rows_for_tests(mh);
                const bool mixedOk = log_count(kUntied) > untied0 && mh[0][0] == 0.0f && mh[1][0] == 0.0f;
                std::printf("d3d12 multiview gate sky eye fix mixed: untied said %d, rows %g %g -> %s\n",
                            log_count(kUntied) - untied0, mh[0][0], mh[1][0], mixedOk ? "PASS" : "CHECK");
                check(mixedOk, "sky eye fix: a second sky pipeline off the grid's map keeps every view the game's");
            }
            // ACE's shape (its log of 28 Dec): three dispatches of one writer, four outputs each, three sets in flight;
            // grid 0 made for the centre, grid 1 for the left eye, the sky reading grid 1's maps: that grid measured, the
            // right eye remapped by it.
            {
                const char* kUntiedAce = "not one made from the grid's map";
                const char* kMany = "rays of more than one grid in one frame count";
                const char* kChosen = "the one whose map the sky reads measured (dispatch 1)";
                const char* kGrids = "d3d12 multiview: sky eye: grids: ";
                AceOpts reads1;
                reads1.reads = 1;
                auto ace_once = [&](int ways, int& untied, int& many, int& chosen, int& grids) {
                    mv::sky_eye_old_for_tests(ways);
                    const int u0 = log_count(kUntiedAce), m0 = log_count(kMany), c0 = log_count(kChosen),
                              g0 = log_count(kGrids);
                    const AceRun a = sky_ace_run(r, uneven, centre, left, reads1);
                    mv::sky_eye_old_for_tests(0);
                    untied = log_count(kUntiedAce) - u0, many = log_count(kMany) - m0, chosen = log_count(kChosen) - c0;
                    grids = log_count(kGrids) - g0;
                    return a;
                };
                int untied = 0, many = 0, chosen = 0, grids = 0;
                const AceRun ace = ace_once(0, untied, many, chosen, grids);
                const bool aceOk = ace.found && untied == 0 && many == 0 && chosen > 0 && grids > 0 &&
                                   ace.rows[0][0] == 0.0f && ace.rows[1][0] != 0.0f;
                std::printf(
                    "d3d12 multiview gate sky eye fix ace shape: sky found %d, untied said %d, more than one grid "
                    "said %d, its own grid measured said %d, grids lines %d, rows %g %g -> %s\n",
                    ace.found, untied, many, chosen, grids, ace.rows[0][0], ace.rows[1][0],
                    aceOk ? "PASS" : "CHECK (the sky's grid not found or not measured)");
                check(aceOk, "sky eye fix: ACE's three dispatches and sets in flight: the sky's own grid measured");
                // The sky on dispatch 0 (grid 0 the left eye's): measured too; the chain by count loses its maps.
                reads1.reads = 0;
                const AceRun on0 = [&] {
                    mv::sky_eye_old_for_tests(0);
                    const int u0 = log_count(kUntiedAce);
                    const AceRun a = sky_ace_run(r, uneven, left, centre, reads1);
                    untied = log_count(kUntiedAce) - u0;
                    return a;
                }();
                const bool on0Ok = on0.found && untied == 0 && on0.rows[0][0] == 0.0f && on0.rows[1][0] != 0.0f;
                std::printf("d3d12 multiview gate sky eye fix ace shape dispatch 0: untied said %d, rows %g %g -> %s\n",
                            untied, on0.rows[0][0], on0.rows[1][0], on0Ok ? "PASS" : "CHECK");
                check(on0Ok, "sky eye fix: ACE's shape with the sky on the first dispatch: measured");
                const std::string story = log_last("untied: the game's own sky for it");
                mv::sky_eye_old_for_tests(1);
                {
                    const int u0 = log_count(kUntiedAce);
                    (void)sky_ace_run(r, uneven, left, centre, reads1);
                    untied = log_count(kUntiedAce) - u0;
                }
                mv::sky_eye_old_for_tests(0);
                reads1.reads = 1;
                const std::string storyOld = log_last("untied: the game's own sky for it");
                const bool byCount = untied > 0 && storyOld.find("last written by cs") != std::string::npos;
                std::printf(
                    "d3d12 multiview gate sky eye fix ace shape control: the chain by count, untied said %d, "
                    "its texture's story told %d -> %s\n",
                    untied, storyOld != story && storyOld.find("last written by cs") != std::string::npos,
                    byCount ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(byCount, "sky eye fix: the control's chain by count drops the sky's map, and says whose it was");
                (void)ace_once(2, untied, many, chosen, grids);
                std::printf(
                    "d3d12 multiview gate sky eye fix ace shape control: the first grid of rays measured, more "
                    "than one grid said %d -> %s\n",
                    many, many > 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(many > 0, "sky eye fix: the control can't tell which grid the sky reads");
            }
            // (the fix off and its launch value let go: sky-b starts the fix again as at a launch)
            mv::set_sky_eye_fix(false);
            mv::sky_eye_fix_launch_for_tests(-1);
        }
    }
    if (partB) {
        mv::set_sky_eye_log(true);
        mv::set_sky_eye_fix(true);  // (as at launch: this part's first call)
        {
            // The sky reading grid 0's maps one frame, grid 1's the next: never remapped with the other grid's rows.
            {
                const char* kSwitch = "the sky's grid changes back and forth";
                AceOpts alt;
                alt.alternate = true;
                const int s0 = log_count(kSwitch);
                const AceRun a = sky_ace_run(r, uneven, centre, left, alt);
                const bool altOk = log_count(kSwitch) > s0 && a.rows[0][0] == 0.0f && a.rows[1][0] == 0.0f;
                std::printf("d3d12 multiview gate sky eye fix grid per frame: its change said %d, rows %g %g -> %s\n",
                            log_count(kSwitch) - s0, a.rows[0][0], a.rows[1][0], altOk ? "PASS" : "CHECK");
                check(altOk, "sky eye fix: a sky reading another grid each frame keeps the game's sky");
                mv::sky_eye_old_for_tests(4);
                const AceRun b = sky_ace_run(r, uneven, centre, left, alt);
                mv::sky_eye_old_for_tests(0);
                const bool remapped = b.rows[0][0] != 0.0f || b.rows[1][0] != 0.0f;
                std::printf("d3d12 multiview gate sky eye fix grid per frame control: not checked, rows %g %g -> %s\n",
                            b.rows[0][0], b.rows[1][0],
                            remapped ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(remapped, "sky eye fix: the control remaps with whichever grid was read");
            }
            // The same grid by what it is (grids 0 and 1 both the left eye's), read alternately: no change, remapped.
            {
                AceOpts alt;
                alt.alternate = true;
                const AceRun a = sky_ace_run(r, uneven, left, left, alt);
                const bool sameOk = a.rows[0][0] == 0.0f && a.rows[1][0] != 0.0f;
                std::printf("d3d12 multiview gate sky eye fix same grid kind: rows %g %g -> %s\n", a.rows[0][0],
                            a.rows[1][0], sameOk ? "PASS" : "CHECK");
                check(sameOk, "sky eye fix: two dispatches of the same grid read in turn are no change");
                mv::sky_eye_old_for_tests(64);
                const AceRun b = sky_ace_run(r, uneven, left, left, alt);
                mv::sky_eye_old_for_tests(0);
                std::printf(
                    "d3d12 multiview gate sky eye fix same grid kind control: by the dispatch's place, rows %g %g "
                    "-> %s\n",
                    b.rows[0][0], b.rows[1][0],
                    b.rows[1][0] == 0.0f ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(b.rows[1][0] == 0.0f, "sky eye fix: the control takes the other dispatch for a change");
            }
            // Two sky pipelines: on the same grid remapped (in either order); on different grids the game's sky, said.
            {
                auto two = [&](int second, bool flip, int ways, int& said) {
                    AceOpts o;
                    o.reads = 1, o.second = second, o.flip = flip;
                    mv::sky_eye_old_for_tests(ways);
                    // (counted in reads, not in lines: the line is said once an episode, which may have begun before)
                    const uint64_t d0 = mv::sky_eye_differ_reads_for_tests();
                    const AceRun a = sky_ace_run(r, uneven, centre, left, o);
                    mv::sky_eye_old_for_tests(0);
                    said = static_cast<int>(mv::sky_eye_differ_reads_for_tests() - d0);
                    return a;
                };
                int said = 0;
                const AceRun oneGrid = two(1, false, 0, said);
                const bool sameOk = oneGrid.rows[1][0] != 0.0f && said == 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix two skies same grid: rows %g %g, reads on different grids %d -> "
                    "%s\n",
                    oneGrid.rows[0][0], oneGrid.rows[1][0], said, sameOk ? "PASS" : "CHECK");
                check(sameOk, "sky eye fix: two sky pipelines on the same grid remapped");
                const AceRun flipSame = two(1, true, 0, said);
                const bool flipSameOk = flipSame.rows[1][0] != 0.0f && said == 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix two skies same grid order flipping: rows %g %g, reads on "
                    "different grids %d -> %s\n",
                    flipSame.rows[0][0], flipSame.rows[1][0], said, flipSameOk ? "PASS" : "CHECK");
                check(flipSameOk, "sky eye fix: two sky pipelines on one grid in either order remapped");
                const AceRun differ = two(0, false, 0, said);
                const bool differOk = differ.rows[0][0] == 0.0f && differ.rows[1][0] == 0.0f && said > 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix two skies different grids: rows %g %g, reads on different grids "
                    "%d -> %s\n",
                    differ.rows[0][0], differ.rows[1][0], said, differOk ? "PASS" : "CHECK");
                check(differOk, "sky eye fix: two sky pipelines on different grids keep the game's sky");
                const AceRun flipDiffer = two(0, true, 0, said);
                const bool flipDifferOk = flipDiffer.rows[0][0] == 0.0f && flipDiffer.rows[1][0] == 0.0f && said > 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix two skies different grids order flipping: rows %g %g, reads on "
                    "different grids %d -> %s\n",
                    flipDiffer.rows[0][0], flipDiffer.rows[1][0], said, flipDifferOk ? "PASS" : "CHECK");
                check(flipDifferOk,
                      "sky eye fix: two sky pipelines on different grids in either order keep the game's");
                const AceRun ctl = two(0, false, 16, said);
                std::printf(
                    "d3d12 multiview gate sky eye fix two skies control: the first pipeline alone, rows %g %g -> "
                    "%s\n",
                    ctl.rows[0][0], ctl.rows[1][0],
                    ctl.rows[1][0] != 0.0f ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(ctl.rows[1][0] != 0.0f, "sky eye fix: the control remaps the second sky with the first's grid");
            }
            // The sky's textures not told for 10 frame counts (its index copy not back): the last rows held.
            {
                AceOpts o;
                o.reads = 1, o.missAt = 300;
                const AceRun a = sky_ace_run(r, uneven, centre, left, o);
                const bool heldOk = a.remappedBefore && a.missDropped == 0;
                std::printf(
                    "d3d12 multiview gate sky eye fix textures not told: remapped before %d, frames dropped to the "
                    "game's read %d -> %s\n",
                    a.remappedBefore, a.missDropped, heldOk ? "PASS" : "CHECK");
                check(heldOk, "sky eye fix: the rows held while the sky's textures aren't told");
                mv::sky_eye_old_for_tests(32);
                const AceRun b = sky_ace_run(r, uneven, centre, left, o);
                mv::sky_eye_old_for_tests(0);
                std::printf(
                    "d3d12 multiview gate sky eye fix textures not told control: no hold, frames dropped %d -> "
                    "%s\n",
                    b.missDropped, b.missDropped > 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(b.remappedBefore && b.missDropped > 0, "sky eye fix: the control drops to the game's read");
            }
            // The head turning 100 to 300 degrees a second, the grid from this count, the one before, and switching: no
            // change seen, the fix on; today's check (edges in the eyes now) does see changes. A real change is seen.
            {
                const char* kChanged = "the sky's grid changed";
                const char* kBack = "the sky's grid changes back and forth";
                auto turning = [&](int lag, int ways, int& said) {
                    AceOpts o;
                    o.reads = 1, o.turnFrom = 100, o.turnTo = 300, o.lag = lag;
                    mv::sky_eye_old_for_tests(ways);
                    const int c0 = log_count(kChanged), b0 = log_count(kBack);
                    const AceRun a = sky_ace_run(r, uneven, centre, left, o);
                    mv::sky_eye_old_for_tests(0);
                    said = log_count(kChanged) - c0 + log_count(kBack) - b0;
                    return a;
                };
                const char* kLag[3] = {"this frame count's", "the count before's", "switching between the two"};
                for (int lag = 0; lag < 3; ++lag) {
                    int said = 0;
                    const AceRun a = turning(lag, 0, said);
                    const bool turnOk = said == 0 && a.rows[0][0] == 0.0f && a.rows[1][0] != 0.0f;
                    std::printf(
                        "d3d12 multiview gate sky eye fix head turning, %s grid: changes said %d, rows %g %g -> %s\n",
                        kLag[lag], said, a.rows[0][0], a.rows[1][0], turnOk ? "PASS" : "CHECK");
                    check(turnOk, "sky eye fix: a turning head is no change of the sky's grid");
                }
                int said = 0;
                (void)turning(2, 256, said);
                std::printf(
                    "d3d12 multiview gate sky eye fix head turning control: edges in the eyes now, changes said %d "
                    "-> %s\n",
                    said, said > 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(said > 0, "sky eye fix: the control takes a turn for a change");
                AceOpts real;
                real.switchAt = 200;
                const int c0 = log_count(kChanged);
                const AceRun a = sky_ace_run(r, uneven, centre, left, real);
                const int seen = log_count(kChanged) - c0;
                // (the change from the centre's grid: the line's "before" edges are the centre grid's)
                const bool fromCentre = seen > 0 && log_last(kChanged).find(
                                                        "before dispatch 0, -55.08 55.08 44.55 "
                                                        "-44.55") != std::string::npos;
                const bool realOk = seen > 0 && fromCentre && a.rows[1][0] != 0.0f;
                std::printf(
                    "d3d12 multiview gate sky eye fix real change: the centre's grid to the left eye's, said %d, rows "
                    "%g %g -> %s\n",
                    seen, a.rows[0][0], a.rows[1][0], realOk ? "PASS" : "CHECK");
                check(realOk, "sky eye fix: a real change of the sky's grid is seen");
            }
            // ACE's real shape (start 17): a grid per eye, a per-eye upscale of each, the sky reading the left eye's
            // upscaled map through row 89 for both eyes (no grid's own output). The lines name dispatch 0 for the
            // sky's texture and dispatch 1 for its twin of the same size and format; the fix refuses as in ACE ("the
            // sky's map written by none of them": kept as the control of a fix to come).
            {
                const char* kNone = "the sky's map written by none of them";
                AceOpts o;
                o.upscale = 1;
                const char* kTwin = "x146 fmt 2 dim 3, hop 1) made by cs";
                const int n0 = log_count(kNone), t0 = log_count(kTwin), tn0 = log_count("its SRV index not found");
                (void)sky_ace_run(r, uneven, left, right, o);
                const int none = log_count(kNone) - n0;
                // (a chain line of a 182x146 hop-1 texture with its index found: each set's in flight is one)
                const int found = (log_count(kTwin) - t0) - (log_count("its SRV index not found") - tn0);
                const std::string reads = log_last("d3d12 multiview: sky eye: the sky reads");
                const std::string twin = log_last("from dispatch 1; its SRV index");
                const bool sky0 =
                    reads.find("hop 1, 182x146 fmt 2, from dispatch 0, last written") != std::string::npos &&
                    reads.find("SRV fmt 2 dim 4") != std::string::npos;
                const bool twin1 = twin.find("(182x146 fmt 2 dim 3, hop 1)") != std::string::npos && found > 0;
                std::printf(
                    "d3d12 multiview gate sky eye ace upscaled: the sky's texture from dispatch 0 named %d, its "
                    "twin from dispatch 1 (same size and format, its index found) %d -> %s\n",
                    sky0, twin1, sky0 && twin1 ? "PASS" : "CHECK");
                std::printf("     log: %s\n     log: %s\n", reads.c_str(), twin.c_str());
                check(sky0 && twin1, "sky eye: the sky's upscaled map and its twin named by their grid dispatch");
                std::printf(
                    "d3d12 multiview gate sky eye ace upscaled control: the remap refused as in ACE, \"%s\" "
                    "said %d -> %s\n",
                    kNone, none, none > 0 ? "FAIL as it must" : "CHECK (not refused as in ACE)");
                check(none > 0, "sky eye: ACE's shape refused by the remap, as in ACE");
                // The right eye's version not made: the picture the same with the fix on and off, bit for bit.
                AceOpts left2 = o;
                left2.upscale = 2;
                const AceRun on = sky_ace_run(r, uneven, left, right, left2);
                left2.fixOff = true;
                const AceRun off = sky_ace_run(r, uneven, left, right, left2);
                const bool samePicture = !on.pixels.empty() && on.pixels == off.pixels;
                std::printf(
                    "d3d12 multiview gate sky eye ace upscaled, the right eye's version not made: the picture "
                    "the same with the fix on and off %d -> %s\n",
                    samePicture, samePicture ? "PASS" : "CHECK");
                check(samePicture, "sky eye: without the right eye's version the game's sky is left bit for bit");
            }
            // The first sky pipeline not told, a second on the same grid: no read on "different grids" (counted in reads).
            {
                AceOpts o;
                o.reads = 1, o.second = 1, o.missAt = 300;
                const uint64_t d0 = mv::sky_eye_differ_reads_for_tests();
                const AceRun a = sky_ace_run(r, uneven, centre, left, o);
                const uint64_t said = mv::sky_eye_differ_reads_for_tests() - d0;
                std::printf(
                    "d3d12 multiview gate sky eye fix first not told: reads on different grids %llu, frames "
                    "dropped %d -> %s\n",
                    static_cast<unsigned long long>(said), a.missDropped,
                    said == 0 && a.missDropped == 0 ? "PASS" : "CHECK");
                check(said == 0 && a.missDropped == 0, "sky eye fix: nothing compared with a first pipeline not told");
                mv::sky_eye_old_for_tests(512);
                const uint64_t d1 = mv::sky_eye_differ_reads_for_tests();
                (void)sky_ace_run(r, uneven, centre, left, o);
                mv::sky_eye_old_for_tests(0);
                const uint64_t saidOld = mv::sky_eye_differ_reads_for_tests() - d1;
                std::printf(
                    "d3d12 multiview gate sky eye fix first not told control: compared anyway, reads on different "
                    "grids %llu -> %s\n",
                    static_cast<unsigned long long>(saidOld),
                    saidOld > 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(saidOld > 0, "sky eye fix: the control says different grids");
            }
            // More sets in flight than the chain's 4 frame counts: still measured.
            {
                AceOpts o;
                o.reads = 1, o.sets = 6;
                const AceRun a = sky_ace_run(r, uneven, centre, left, o);
                const bool setsOk = a.rows[0][0] == 0.0f && a.rows[1][0] != 0.0f;
                std::printf("d3d12 multiview gate sky eye fix six sets in flight: rows %g %g -> %s\n", a.rows[0][0],
                            a.rows[1][0], setsOk ? "PASS" : "CHECK");
                check(setsOk, "sky eye fix: six sets in flight measured");
            }
            // A tied pipeline's map in hop 1 while the chain's walk is closed: kept fresh by its reads.
            {
                const int now = mv::sky_eye_verdict_case_for_tests(5, false),
                          old = mv::sky_eye_verdict_case_for_tests(5, true);
                std::printf("d3d12 multiview gate sky eye fix closed chain: verdict %d (1 tied) -> %s\n", now,
                            now == 1 ? "PASS" : "CHECK");
                check(now == 1, "sky eye fix: a closed chain keeps the textures tied pipelines read");
                std::printf("d3d12 multiview gate sky eye fix closed chain control: not refreshed, verdict %d -> %s\n",
                            old, old != 1 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(old != 1, "sky eye fix: the control ages the map out");
            }
            // No sky drawn for 4 s (a loading screen), then again: no missing-stamp line; by time (as before) one.
            {
                const char* kFrames = "none read back for 90 frame counts";
                const char* kTime = "none read back for 3 s";
                AceOpts stall;
                stall.stall = true;
                stall.reads = 1;
                const int f0 = log_count(kFrames), t0 = log_count(kTime);
                (void)sky_ace_run(r, uneven, centre, left, stall);
                const bool stallOk = log_count(kFrames) == f0 && log_count(kTime) == t0;
                std::printf("d3d12 multiview gate sky eye stall: missing-stamp lines %d -> %s\n",
                            log_count(kFrames) - f0 + log_count(kTime) - t0, stallOk ? "PASS" : "CHECK");
                check(stallOk, "sky eye: a stall of the game's frames isn't taken for missing stamps");
                mv::sky_eye_old_for_tests(8);
                (void)sky_ace_run(r, uneven, centre, left, stall);
                mv::sky_eye_old_for_tests(0);
                const int byTime = log_count(kTime) - t0;
                std::printf("d3d12 multiview gate sky eye stall control: by time, its line said %d -> %s\n", byTime,
                            byTime > 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(byTime > 0, "sky eye: the control by time says the stall is a miss");
            }
            // The chain's cap: 70 new textures at once say it; 60 don't.
            {
                const bool hit = mv::sky_eye_chain_cap_for_tests(70), under = mv::sky_eye_chain_cap_for_tests(60);
                std::printf("d3d12 multiview gate sky eye chain cap: 70 textures said %d -> %s\n", hit,
                            hit ? "PASS" : "CHECK");
                check(hit, "sky eye: the chain's cap said when hit");
                std::printf("d3d12 multiview gate sky eye chain cap control: 60 textures said %d -> %s\n", under,
                            !under ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(!under, "sky eye: under the cap nothing said");
            }
            // A released pipeline's slot read back after another was made at its address: never the new one's verdict.
            {
                const int b = mv::sky_eye_verdict_case_for_tests(0, false),
                          stale = mv::sky_eye_verdict_case_for_tests(0, true);
                std::printf("d3d12 multiview gate sky eye fix reused address: B's verdict %d (1 tied) -> %s\n", b,
                            b == 1 ? "PASS" : "CHECK (A's late slot decided B)");
                check(b == 1, "sky eye fix: a pipeline made at a released one's address is judged by its own draws");
                std::printf(
                    "d3d12 multiview gate sky eye fix reused address control: slots judged by address alone, B's "
                    "verdict %d -> %s\n",
                    stale, stale == 2 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(stale == 2, "sky eye fix: the control takes A's late slot for B");
            }
            // A tied pipeline's map remade (a level load, a resolution or upscaler change): tied again, the rows held.
            {
                int held = 0, heldOld = 0;
                const int now = mv::sky_eye_verdict_case_for_tests(1, false, &held);
                const int old = mv::sky_eye_verdict_case_for_tests(1, true, &heldOld);
                std::printf(
                    "d3d12 multiview gate sky eye fix maps remade: verdict %d (1 tied), rows held %d read(s) -> %s\n",
                    now, held, now == 1 && held > 0 ? "PASS" : "CHECK");
                check(now == 1 && held > 0, "sky eye fix: a tied pipeline whose map is remade ends tied again");
                std::printf(
                    "d3d12 multiview gate sky eye fix maps remade control: one read off the map unties for good, "
                    "verdict %d -> %s\n",
                    old, old == 2 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(old == 2, "sky eye fix: the control unties for good");
            }
            // One read that can't tell (a descriptor not followed) is no verdict.
            {
                const int now = mv::sky_eye_verdict_case_for_tests(2, false),
                          old = mv::sky_eye_verdict_case_for_tests(2, true);
                std::printf("d3d12 multiview gate sky eye fix one miss: verdict %d (1 tied) -> %s\n", now,
                            now == 1 ? "PASS" : "CHECK");
                check(now == 1, "sky eye fix: one read that can't tell doesn't untie");
                std::printf(
                    "d3d12 multiview gate sky eye fix one miss control: the miss taken as off the map, verdict %d "
                    "-> %s\n",
                    old, old == 2 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(old == 2, "sky eye fix: the control unties on a miss");
            }
            // A pipeline carrying the rule but never measured keeps every view the game's.
            {
                const int now = mv::sky_eye_verdict_case_for_tests(3, false),
                          old = mv::sky_eye_verdict_case_for_tests(3, true);
                std::printf("d3d12 multiview gate sky eye fix unmeasured: remap %d (0 blocked) -> %s\n", now,
                            now == 0 ? "PASS" : "CHECK");
                check(now == 0, "sky eye fix: a pipeline carrying the rule unmeasured blocks the remap");
                std::printf(
                    "d3d12 multiview gate sky eye fix unmeasured control: unmeasured pipelines not counted, remap "
                    "%d -> %s\n",
                    old, old == 1 ? "FAIL as it must" : "CHECK (the control didn't fail)");
                check(old == 1, "sky eye fix: the control remaps past it");
            }
            // Rows let go on another device's session.
            SkyOpts until;
            until.untilRemap = true;
            (void)sky_run(r, uneven, &left, kGridW, until);
            float before[2][8], after[2][8];
            mv::sky_eye_rows_for_tests(before);
            mv::sky_eye_reset_for_tests();
            mv::sky_eye_rows_for_tests(after);
            const bool cleared = before[1][0] != 0.0f && after[0][0] == 0.0f && after[1][0] == 0.0f;
            std::printf("d3d12 multiview gate sky eye fix device change: right row before %g, after %g %g -> %s\n",
                        before[1][0], after[0][0], after[1][0], cleared ? "PASS" : "CHECK");
            check(cleared, "sky eye fix: a device change lets the rows go");
            // The key off live: its line said, every row the game's read.
            mv::set_sky_eye_fix(false);
            const char* kOff = "d3d12 multiview: sky eye fix: in force: off";
            const int off0 = log_count(kOff);
            (void)sky_run(r, uneven, &left, kGridW);
            float zero[2][8];
            mv::sky_eye_rows_for_tests(zero);
            const bool offSaid = log_count(kOff) == off0 + 1 && zero[0][0] == 0.0f && zero[1][0] == 0.0f;
            std::printf(
                "d3d12 multiview gate sky eye fix rows control: the key off live, its line said and rows %g %g -> "
                "%s\n",
                zero[0][0], zero[1][0], offSaid ? "FAIL as it must" : "CHECK");
            check(offSaid, "sky eye fix: the key off live is said and its rows are the game's read");
            // (the rest of this test as a session without the fix: no twin made from here on carries the rule)
            mv::sky_eye_fix_launch_for_tests(-1);
        }
    }
    if (partD) {  // (the sky's own map: its own part)
        mv::set_sky_eye_log(true);
        // The sky's own map in ACE's shape: the right eye reads its own upscaled map (the picture of a run whose sky
        // reads that map for both eyes), the left eye as the game's; without it the right eye differs. Not made,
        // not readable at the sky's draw: the picture the same as with the key off, bit for bit. Made again (a
        // settings change): found anew.
        {
            mv::sky_own_launch_for_tests(1);
            auto half = [](const std::vector<float>& px, int e) {
                std::vector<float> out;
                for (UINT y = 0; y < kEye && px.size() >= size_t(kAtlasW) * kEye * 4; ++y)
                    out.insert(out.end(), px.begin() + (size_t(y) * kAtlasW + e * kEye) * 4,
                               px.begin() + (size_t(y) * kAtlasW + (e + 1) * kEye) * 4);
                return out;
            };
            AceOpts base;
            base.upscale = 1;
            AceOpts refO = base, onO = base;
            refO.upReads = 1, onO.own = true;
            const int found0 = log_count("sky own map: paired: ");
            const AceRun ref = sky_ace_run(r, uneven, left, right, refO);
            const AceRun off = sky_ace_run(r, uneven, left, right, base);
            const AceRun on = sky_ace_run(r, uneven, left, right, onO);
            const int found = log_count("sky own map: paired: ") - found0;
            const bool rightOwn = !on.pixels.empty() && half(on.pixels, 1) == half(ref.pixels, 1);
            const bool leftGame = !on.pixels.empty() && half(on.pixels, 0) == half(off.pixels, 0);
            const bool offDiffers = half(off.pixels, 1) != half(ref.pixels, 1);
            std::printf(
                "d3d12 multiview gate sky own map: the right eye as its own map's %d, the left eye the "
                "game's %d, pairs %d (lines %d) -> %s\n",
                rightOwn, leftGame, on.pairs, found, rightOwn && leftGame && on.pairs > 0 ? "PASS" : "CHECK");
            std::printf("     log: %s\n", log_last("sky own map: paired: ").c_str());
            check(rightOwn && leftGame && on.pairs > 0, "sky own map: the right eye reads its own map");
            std::printf(
                "d3d12 multiview gate sky own map control: the key off, the right eye the left's map, "
                "differs %d -> %s\n",
                offDiffers, offDiffers ? "FAIL as it must" : "CHECK (the eyes alike without it)");
            check(offDiffers, "sky own map: without it the right eye reads the left eye's map");
            // (not made, not readable: untouched, a line why)
            for (int k = 0; k < 2; ++k) {
                AceOpts a = base;
                if (k == 0)
                    a.upscale = 2;
                else
                    a.rightReadable = false;
                const char* kWhy = k == 0 ? "no right eye's version" : "state at the sky's draw not known";
                const int w0 = log_count(kWhy);
                const AceRun gameOnly = sky_ace_run(r, uneven, left, right, a);
                a.own = true;
                const AceRun tried = sky_ace_run(r, uneven, left, right, a);
                const int said = log_count(kWhy) - w0;
                const bool untouched = !tried.pixels.empty() && tried.pixels == gameOnly.pixels;
                std::printf(
                    "d3d12 multiview gate sky own map, %s: the picture as with the key off %d, pairs %d, "
                    "\"%s\" said %d -> %s\n",
                    k == 0 ? "the right eye's version not made" : "it not readable at the sky's draw", untouched,
                    tried.pairs, kWhy, said, untouched && tried.pairs == 0 && said > 0 ? "PASS" : "CHECK");
                check(untouched && tried.pairs == 0 && said > 0, "sky own map: not found for certain, the game's sky");
            }
            // (made again at another address, views in the same slots: the old pair let go, found anew)
            AceOpts again = onO;
            again.remakeAt = 150;
            const int go0 = log_count("sky own map: paired: "), let0 = log_count("sky own map: let go: ");
            const AceRun re = sky_ace_run(r, uneven, left, right, again);
            const int lines = log_count("sky own map: paired: ") - go0,
                      letGo = log_count("sky own map: let go: ") - let0;
            const bool anew = !re.pixels.empty() && half(re.pixels, 1) == half(ref.pixels, 1) && re.pairs > 0;
            std::printf(
                "d3d12 multiview gate sky own map, made again: found anew %d (pair lines %d, let go %d) "
                "-> %s\n",
                anew, lines, letGo, anew && letGo > 0 ? "PASS" : "CHECK");
            check(anew && letGo > 0, "sky own map: textures made again, the old pairs let go and found anew");
            // The key asked at launch, off live for longer than the chain keeps a texture unseen, on again: paired
            // again (the walk stays open). Control (the walk closed once the sky is tied, as before): not paired.
            {
                AceOpts back = onO;
                back.ownOffAt = 130, back.ownOnAt = 230;
                const AceRun onAgain = sky_ace_run(r, uneven, left, right, back);
                const bool paired =
                    !onAgain.pixels.empty() && half(onAgain.pixels, 1) == half(ref.pixels, 1) && onAgain.pairs > 0;
                std::printf(
                    "d3d12 multiview gate sky own map, off live 100 frames (its pairs let go) then on: paired again "
                    "%d, pairs "
                    "%d -> %s\n",
                    paired, onAgain.pairs, paired ? "PASS" : "CHECK");
                check(paired, "sky own map: the key off live a while and on again pairs again");
                mv::sky_eye_old_for_tests(8192 | 262144);  // (and no makers kept, as before)
                const AceRun closed = sky_ace_run(r, uneven, left, right, back);
                mv::sky_eye_old_for_tests(0);
                std::printf(
                    "d3d12 multiview gate sky own map, off live then on, control: the walk closed as "
                    "before, pairs %d -> %s\n",
                    closed.pairs, closed.pairs == 0 ? "FAIL as it must" : "CHECK (the control paired)");
                check(closed.pairs == 0, "sky own map: with the walk closed the right versions are lost");
            }
            // The state log in ACE's shape: the right eye's version written on a list of its own and left in
            // UNORDERED_ACCESS; its lines read back. Control: readable on the sky's list, the answers differ.
            {
                auto run_lines = [&](const AceOpts& a) {
                    auto text = [] {
                        std::ifstream f(simqvfr::log_file(), std::ios::binary);
                        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    };
                    const size_t from = text().size();
                    (void)sky_ace_run(r, uneven, left, right, a);
                    const std::string all = text();
                    std::vector<std::string> got;
                    for (size_t at = std::min(from, all.size()); at < all.size();) {
                        const size_t nl = all.find('\n', at);
                        const std::string s = all.substr(at, (nl == std::string::npos ? all.size() : nl) - at);
                        if (s.find("sky state: ") != std::string::npos || s.find("own map in force") != std::string::npos)
                            got.push_back(s);
                        at = nl == std::string::npos ? all.size() : nl + 1;
                    }
                    return got;
                };
                auto has = [](const std::vector<std::string>& v, const char* a, const char* b = nullptr) {
                    for (const std::string& s : v)
                        if (s.find(a) != std::string::npos && (!b || s.find(b) != std::string::npos)) return true;
                    return false;
                };
                AceOpts ace = onO;
                ace.rightReadable = false, ace.otherList = true;
                AceOpts readable = onO;
                const auto la = run_lines(ace), lb = run_lines(readable);
                auto ace_shape = [&](const std::vector<std::string>& v) {
                    return has(v, "the other eye's version's state not known at the sky's draw",
                               "no transition recorded") &&
                           has(v, "the other eye's version's state", "last written by a dispatch on another list") &&
                           has(v, "both eyes read index", "the left eye's") &&
                           has(v, "other eye's version: texture", "the right eye's") &&
                           has(v, "the sky's draw: on list") &&
                           has(v, "own map in force for the right eye: no: ", "state at the sky's draw not known");
                };
                const bool okA = ace_shape(la);
                std::printf("d3d12 multiview gate sky state log, ACE's shape: lines %zu, the answers as ACE's -> %s\n",
                            la.size(), okA ? "PASS" : "CHECK");
                for (const std::string& s : la) std::printf("     log: %s\n", s.c_str());
                check(okA, "sky state log: the right version's state, lists and route said in ACE's shape");
                const bool okB = has(lb, "the other eye's version's state 0x80 at the sky's draw", "on the sky's list") &&
                                 has(lb, "own map in force for the right eye: yes");
                std::printf(
                    "d3d12 multiview gate sky state log control: readable on the sky's list, ACE's answers %d, "
                    "its own %d -> %s\n",
                    ace_shape(lb), okB, !ace_shape(lb) && okB ? "FAIL as it must" : "CHECK");
                for (const std::string& s : lb) std::printf("     log: %s\n", s.c_str());
                check(!ace_shape(lb) && okB, "sky state log: another case's answers differ");
            }
            // ---- the own map's guards (each with a control that must fail without it) ----
            {
                auto paired_index = [] {  // (the right index of the last "paired:" line; -1: none)
                    const std::string l = log_last("sky own map: paired: ");
                    const size_t at = l.find(") with index ");
                    return at == std::string::npos ? -1 : std::atoi(l.c_str() + at + 13);
                };
                auto gate = [&](const char* name, bool ok, const std::string& detail) {
                    std::printf("d3d12 multiview gate sky own map guard, %s: %s -> %s\n", name, detail.c_str(),
                                ok ? "PASS" : "CHECK");
                    check(ok, (std::string("sky own map guard: ") + name).c_str());
                };
                auto control = [&](const char* name, bool fails, const std::string& detail) {
                    std::printf("d3d12 multiview gate sky own map guard, %s, control: %s -> %s\n", name, detail.c_str(),
                                fails ? "FAIL as it must" : "CHECK (the control didn't fail)");
                    check(fails, (std::string("sky own map guard control: ") + name).c_str());
                };
                (void)errors("before the own map's guards");
                // (1) a view of the right map at a lower index, another view (an earlier texture's look)
                {
                    AceOpts a = onO;
                    a.plant = 1;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const bool own = !run.pixels.empty() && half(run.pixels, 1) == half(ref.pixels, 1) && run.pairs > 0;
                    gate("a stale view made otherwise at a lower index", own,
                         "the right eye as its own map's " + std::to_string(own) + ", pairs " +
                             std::to_string(run.pairs) + ", index " + std::to_string(paired_index()));
                    mv::sky_eye_old_for_tests(16384);
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    control("a stale view made otherwise at a lower index", old.pairs == 0,
                            "the first record taken: pairs " + std::to_string(old.pairs) + "; " +
                                log_last("sky own map: a read not paired: "));
                }
                // (2) the same view, written before the map counts as made (an earlier texture at its address)
                {
                    AceOpts a = onO;
                    a.plant = 2;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int at = paired_index();
                    gate("a stale view that looks the same, written before the map was made", run.pairs > 0 && at >= 6,
                         "pairs " + std::to_string(run.pairs) + ", the right index " + std::to_string(at) +
                             " (the stale ones below 6)");
                    std::printf("     log: %s\n", log_last("sky own map: paired: ").c_str());
                    mv::sky_eye_old_for_tests(16384);
                    (void)sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    const int oldAt = paired_index();
                    control("a stale view that looks the same", oldAt >= 0 && oldAt < 6,
                            "the first record taken: the right index " + std::to_string(oldAt));
                }
                // (3) the right maps released, their slots left as they were: let go at once, no read of them
                {
                    AceOpts a = onO;
                    a.releaseRightAt = 150;
                    const int gone0 = log_count("sky own map: let go at once: ");
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int errs = errors("the right maps released");
                    const int gone = log_count("sky own map: let go at once: ") - gone0;
                    const bool game = !run.pixels.empty() && half(run.pixels, 1) == half(off.pixels, 1);
                    gate("the right map released, its slot not written again",
                         gone > 0 && run.pairs == 0 && !errs && game,
                         "let go at once " + std::to_string(gone) + ", pairs " + std::to_string(run.pairs) +
                             ", the right eye the game's " + std::to_string(game) + ", debug layer errors " +
                             std::to_string(errs));
                    mv::sky_eye_old_for_tests(32768);
                    const int g1 = log_count("sky own map: let go at once: ");
                    (void)sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    (void)errors("the right maps released, control");
                    control("the right map released", log_count("sky own map: let go at once: ") == g1,
                            "kept until the next rows: let go at once said " +
                                std::to_string(log_count("sky own map: let go at once: ") - g1));
                }
                // (4) the right map left in UNORDERED_ACCESS after it was paired: let go at the next read
                {
                    AceOpts a = onO;
                    a.rightUavAt = 150;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int errs = errors("the right map to UNORDERED_ACCESS");
                    const bool game = !run.pixels.empty() && half(run.pixels, 1) == half(off.pixels, 1);
                    gate("the right map to UNORDERED_ACCESS after pairing", run.pairs == 0 && !errs && game,
                         "pairs " + std::to_string(run.pairs) + ", the right eye the game's " + std::to_string(game) +
                             ", debug layer errors " + std::to_string(errs) + "; " +
                             log_last("sky own map: no pair at a sky draw"));
                    mv::sky_eye_old_for_tests(65536);
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    const int errs2 = errors("the right map to UNORDERED_ACCESS, control");
                    mv::sky_eye_old_for_tests(0);
                    control("the right map to UNORDERED_ACCESS", old.pairs > 0 || errs2 > 0,
                            "checked only when paired: pairs " + std::to_string(old.pairs) + ", debug layer errors " +
                                std::to_string(errs2));
                }
                // (5) five live switches with both sky maps per eye (maps made again, views at new indices); then two
                // more whose right views come 40 frames late: refused, then paired again
                {
                    AceOpts a2 = onO, r2 = refO;
                    a2.twoMaps = r2.twoMaps = true, a2.sets = r2.sets = 1;
                    const AceRun ref2 = sky_ace_run(r, uneven, left, right, r2);
                    a2.switches = 5;
                    const int p0 = log_count("sky own map: paired: ");
                    const AceRun run = sky_ace_run(r, uneven, left, right, a2);
                    const int errs = errors("five live switches");
                    const int paired = log_count("sky own map: paired: ") - p0;
                    const bool own = !run.pixels.empty() && half(run.pixels, 1) == half(ref2.pixels, 1);
                    gate("five live switches, two maps an eye", own && run.pairs >= 2 && paired >= 12 && !errs,
                         "pair lines " + std::to_string(paired) +
                             " (2 a switch and 2 at the start), pairs at the end " + std::to_string(run.pairs) +
                             ", the right eye as its own maps' " + std::to_string(own) + ", debug layer errors " +
                             std::to_string(errs));
                    std::printf("     heap scans %llu in %d frames\n", static_cast<unsigned long long>(run.scans),
                                run.frames);
                    gate("heap scans", run.scans <= static_cast<uint64_t>(run.frames / 20 + 40),
                         std::to_string(run.scans) + " in " + std::to_string(run.frames) + " frames");
                    a2.switches = 2, a2.lateViews = 40;
                    const int ref0 = log_count("has no view to pair");
                    const AceRun late = sky_ace_run(r, uneven, left, right, a2);
                    const int refused = log_count("has no view to pair") - ref0;
                    const bool back =
                        !late.pixels.empty() && half(late.pixels, 1) == half(ref2.pixels, 1) && late.pairs >= 2;
                    gate("a refusal that recovers", refused > 0 && back,
                         "refused " + std::to_string(refused) + ", paired again " + std::to_string(back));
                }
                // (6) all or nothing: one of the two maps' right views missing: no pair at all, the right eye the game's
                {
                    AceOpts a2 = onO, o2 = base;
                    a2.twoMaps = o2.twoMaps = true, a2.sets = o2.sets = 1, a2.oneRightView = true;
                    const AceRun game = sky_ace_run(r, uneven, left, right, o2);
                    const AceRun run = sky_ace_run(r, uneven, left, right, a2);
                    const bool none = !run.pixels.empty() && half(run.pixels, 1) == half(game.pixels, 1);
                    gate("pairs for every sample or none", none,
                         "the right eye the game's " + std::to_string(none) + "; " +
                             log_last("sky own map: a read not paired: "));
                    mv::sky_eye_old_for_tests(131072);
                    const AceRun mixed = sky_ace_run(r, uneven, left, right, a2);
                    mv::sky_eye_old_for_tests(0);
                    control("pairs for every sample or none", half(mixed.pixels, 1) != half(game.pixels, 1),
                            "the pairs used as they are: the right eye mixes its own map with the left's");
                }
                // (7) a frame recorded, then the right maps released before it runs: no pair in any slot by then
                {
                    AceOpts a = onO;
                    a.inFlightAt = 150;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int errs = errors("released with a frame in flight");
                    gate("released with a recorded frame not yet run", !run.rowsAfterRelease && !errs,
                         "a slot still pairs " + std::to_string(run.rowsAfterRelease) + ", debug layer errors " +
                             std::to_string(errs));
                    a.inFlightRun = false;  // (the control's frame never runs)
                    mv::sky_eye_old_for_tests(32768 | 65536);
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    (void)errors("released in flight, control");
                    control("released with a recorded frame not yet run", old.rowsAfterRelease,
                            "a slot still pairs " + std::to_string(old.rowsAfterRelease));
                }
                // (9) the pairs let go between a frame's rows and their copies: that slot no pair after the copies
                {
                    AceOpts a = onO;
                    a.raceAt = 200;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    gate("let go between the rows and their copies", !run.rowsAfterRace,
                         "a slot holds a pair after that frame " + std::to_string(run.rowsAfterRace));
                    mv::sky_eye_old_for_tests(16777216);  // (cleared before the count raised: the race's window)
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    control("let go between the rows and their copies", old.rowsAfterRace,
                            "cleared, then counted: a slot holds a pair " + std::to_string(old.rowsAfterRace));
                }
                // (10) the right maps' views copied in from a CPU heap with no stamps: no pair (their age not known)
                {
                    AceOpts a = onO;
                    a.copyCpu = true;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    gate("a copy from a heap with no stamps", run.pairs == 0,
                         "pairs " + std::to_string(run.pairs) + "; " + log_last("sky own map: a read not paired: "));
                    mv::view_ages_copy_fresh_for_tests(true);
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    mv::view_ages_copy_fresh_for_tests(false);
                    control("a copy from a heap with no stamps", old.pairs > 0,
                            "stamped fresh when copied: pairs " + std::to_string(old.pairs));
                }
                // (11) an aliasing barrier naming no resource with committed pairs: kept (only placed ones alias)
                {
                    AceOpts a = onO;
                    a.aliasAt = 200;
                    const int n0 = log_count("named by an aliasing barrier");
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int said = log_count("named by an aliasing barrier") - n0;
                    gate("an aliasing barrier with committed pairs", said == 0 && run.pairs > 0,
                         "let go " + std::to_string(said) + ", pairs " + std::to_string(run.pairs) + "; " +
                             log_last("aliasing barriers "));
                    mv::sky_eye_old_for_tests(2097152);
                    const int n1 = log_count("named by an aliasing barrier");
                    (void)sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    control("an aliasing barrier with committed pairs", log_count("named by an aliasing barrier") > n1,
                            "any pair let go: said " + std::to_string(log_count("named by an aliasing barrier") - n1));
                }
                // (12) refused for its state (the right map never readable): no heap scan
                {
                    AceOpts a = onO;
                    a.rightReadable = false;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    gate("no heap scan while refused for its state", run.scans == 0,
                         std::to_string(run.scans) + " scan(s) in " + std::to_string(run.frames) + " frames");
                    mv::sky_eye_old_for_tests(1048576);
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    control("no heap scan while refused for its state", old.scans > 0,
                            "the scan first: " + std::to_string(old.scans) + " scan(s)");
                }
                // (13) the maps made readable on the writers' list, submitted before the sky's on the same queue: paired;
                // on another queue: no pair
                {
                    AceOpts a = onO;
                    a.otherList = a.transOnWriter = true;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int errs = errors("two lists in order");
                    const bool own = !run.pixels.empty() && half(run.pixels, 1) == half(ref.pixels, 1) && run.pairs > 0;
                    gate("two lists in order on one queue", own && !errs,
                         "the right eye as its own map's " + std::to_string(own) + ", pairs " +
                             std::to_string(run.pairs) + ", debug layer errors " + std::to_string(errs));
                    mv::sky_eye_old_for_tests(4194304);
                    const AceRun old = sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    control("two lists in order on one queue", old.pairs == 0,
                            "the same list as the left's only: pairs " + std::to_string(old.pairs));
                    a.otherQueue = true;
                    const AceRun q2 = sky_ace_run(r, uneven, left, right, a);
                    const int errs2 = errors("two lists on two queues");
                    const bool game = !q2.pixels.empty() && half(q2.pixels, 1) == half(off.pixels, 1);
                    gate("the writers' list on another queue", game && !errs2,
                         "the right eye the game's " + std::to_string(game) + ", debug layer errors " +
                             std::to_string(errs2) + "; " + log_last("sky own map: no pair at a submission"));
                    mv::sky_eye_old_for_tests(8388608);
                    const AceRun any = sky_ace_run(r, uneven, left, right, a);
                    mv::sky_eye_old_for_tests(0);
                    (void)errors("two queues, control");
                    control("the writers' list on another queue", half(any.pixels, 1) != half(off.pixels, 1),
                            "any order taken: the right eye differs from the game's " +
                                std::to_string(half(any.pixels, 1) != half(off.pixels, 1)));
                }
                // (14) the writers' list run once, reset and recorded again with the move, submitted after the sky's:
                // its earlier recording's booking doesn't count: no pair at the sky's submission
                {
                    AceOpts a = onO;
                    a.otherList = a.transOnWriter = a.reuseWriter = true;
                    (void)errors("before the reused writers' list");
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    const int errs = errors("the reused writers' list");
                    const bool game = !run.pixels.empty() && half(run.pixels, 1) == half(off.pixels, 1);
                    gate("a list submitted, reset and recorded again", game && !errs,
                         "the right eye the game's " + std::to_string(game) + ", debug layer errors " +
                             std::to_string(errs) + "; " + log_last("sky own map: no pair at a submission"));
                    mv::sky_eye_old_for_tests(33554432);
                    (void)sky_ace_run(r, uneven, left, right, a);
                    const int errs2 = errors("the reused writers' list, control");
                    mv::sky_eye_old_for_tests(0);
                    control("a list submitted, reset and recorded again", errs2 > 0,
                            "any recording taken: debug layer errors " + std::to_string(errs2));
                }
                // (8) a bindless range from register 3: no pair, the game's sky
                {
                    AceOpts a = base;
                    a.lower = 3;
                    const AceRun game = sky_ace_run(r, uneven, left, right, a);
                    a.own = true;
                    const AceRun run = sky_ace_run(r, uneven, left, right, a);
                    gate("a bindless range from register 3",
                         run.pairs == 0 && !run.pixels.empty() && run.pixels == game.pixels,
                         "pairs " + std::to_string(run.pairs) + ", the picture as with the key off " +
                             std::to_string(run.pixels == game.pixels));
                }
            }
            mv::sky_own_launch_for_tests(0);
        }
    }
    if (partC) {
        mv::set_sky_eye_log(true);
        // A grid writer whose grid went back and forth, released and another made at its address, then one real
        // change: said once, not taken as back and forth. Control (the check kept across, as before): not said.
        {
            int altNow = -1, altOld = -1;
            const int now = mv::sky_eye_change_case_for_tests(false, &altNow);
            const int old = mv::sky_eye_change_case_for_tests(true, &altOld);
            const bool madeOk = now == 1 && altNow == 0;
            std::printf(
                "d3d12 multiview gate sky eye fix writer made again: the real change said %d, back and forth "
                "%d -> %s\n",
                now, altNow, madeOk ? "PASS" : "CHECK");
            check(madeOk, "sky eye fix: a grid writer made again at its address starts the change check again");
            std::printf(
                "d3d12 multiview gate sky eye fix writer made again control: kept across, said %d, back and "
                "forth %d -> %s\n",
                old, altOld, old == 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
            check(old == 0, "sky eye fix: the control carries the old writer's back and forth over");
            // A frame's read between the release and the new writer: the made-again line still said.
            int lineNow = 0, lineOld = 0;
            (void)mv::sky_eye_change_case_for_tests(false, nullptr, &lineNow, true);
            (void)mv::sky_eye_change_case_for_tests(true, nullptr, &lineOld, true);
            std::printf("d3d12 multiview gate sky eye fix writer made again, a read between: its line said %d -> %s\n",
                        lineNow, lineNow == 1 ? "PASS" : "CHECK");
            check(lineNow == 1, "sky eye fix: the made-again line survives a read while no writer is known");
            std::printf(
                "d3d12 multiview gate sky eye fix writer made again, a read between, control: the line as "
                "before, said %d -> %s\n",
                lineOld, lineOld == 0 ? "FAIL as it must" : "CHECK (the control didn't fail)");
            check(lineOld == 0, "sky eye fix: the control loses the line");
        }
        // The packing worker late: a grid writer's work queued for pipeline A, then B made at A's address before the
        // worker reads it: neither A's MSAA record nor its grid written for B. Control (the claim off): both written.
        {
            static const char atA = 0, atB = 0;  // (addresses of our own: no pipeline of the game's)
            std::string err;
            const auto cs = dxil::compile_hlsl(kGridCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
            auto late = [&](const void* at) {
                mv::pipeline_made_for_tests(at);  // (A made, its work queued at this generation)
                const uint64_t gen = mv::pipeline_gen_for_tests(at);
                mv::pipeline_made_for_tests(at);  // (A released, B made at its address)
                mv::packing_check_for_tests(at, cs, true, true, gen);
                return std::pair<bool, bool>{mv::msaa_pipe_known_for_tests(at), mv::sky_eye_grid_known_for_tests(at)};
            };
            const auto now = late(&atA);
            mv::packing_claim_off_for_tests(true);
            const auto old = late(&atB);
            mv::packing_claim_off_for_tests(false);
            const bool lateOk = !cs.empty() && !now.first && !now.second;
            std::printf(
                "d3d12 multiview gate packing worker late: the released pipeline's MSAA record written %d, "
                "its grid %d -> %s\n",
                now.first, now.second, lateOk ? "PASS" : "CHECK");
            check(lateOk, "pipelines: the worker's results never land on a pipeline made since at the address");
            std::printf(
                "d3d12 multiview gate packing worker late control: the claim off, MSAA record %d, grid %d -> "
                "%s\n",
                old.first, old.second, old.first && old.second ? "FAIL as it must" : "CHECK (the control didn't fail)");
            check(old.first && old.second, "pipelines: the control writes the released one's results");
        }
        // The centre's grid (both eyes' span), and symmetric eyes (the grid fits both).
        {
            const SkyRun c = sky_run(r, uneven, &centre, 2 * kGridW);
            const SkyRun s = sky_run(r, same, &sym, kGridW);
            const bool ok = c.line.find("it is the centre's") != std::string::npos &&
                            s.line.find("the grid fits each eye") != std::string::npos;
            std::printf("d3d12 multiview gate sky eye grid centre and symmetric: \"%s\"; \"%s\" -> %s\n",
                        c.line.c_str(), s.line.c_str(), ok ? "PASS" : "CHECK");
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
        // Jittered projections: the line said once over the run; a real change (the grid switched to the centre's) once
        // more (the control).
        {
            SkyOpts so;
            so.jitter = true;
            so.gridAfter = &centre;
            const SkyRun run = sky_run(r, uneven, &left, kGridW, so);
            const bool ok = run.lines - run.linesAfter == 1, fails = run.linesAfter == 1;
            std::printf("d3d12 multiview gate sky eye jitter quiet: grid lines before the switch %d -> %s\n",
                        run.lines - run.linesAfter, ok ? "PASS" : "CHECK");
            std::printf("d3d12 multiview gate sky eye jitter quiet control: the grid switched, lines after %d -> %s\n",
                        run.linesAfter, fails ? "FAIL as it must" : "CHECK");
            if (!ok || !fails)
                log_print("d3d12 multiview: sky eye: ", std::max(0, log_count("d3d12 multiview: sky eye: ") - 6));
            check(ok && fails, "sky eye: jittered rows say nothing new; a real change is said once");
        }
        // The picture: the same bytes with the measuring on and off; and the game's second dispatch after ours reads its
        // own arguments (every texel of the map it writes right).
        {
            SkyOpts so;
            so.second = true;
            const SkyRun on = sky_run(r, uneven, &left, kGridW, so);
            mv::set_sky_eye_log(false);
            const SkyRun off = sky_run(r, uneven, &left, kGridW, so);
            mv::set_sky_eye_log(true);
            const bool samePixels = !on.pixels.empty() && on.pixels.size() == off.pixels.size() &&
                                    std::memcmp(on.pixels.data(), off.pixels.data(), on.pixels.size() * 4) == 0;
            const bool second = on.mapWrong == 0 && off.mapWrong == 0 &&
                                on.line.find("2 dispatch(es) a frame count, 2 of its rays") != std::string::npos;
            std::printf(
                "d3d12 multiview gate sky eye picture: bytes the same on and off %d, the game's second dispatch "
                "wrong texels on %d off %d, line \"%s\" -> %s\n",
                samePixels, on.mapWrong, off.mapWrong, on.line.c_str(), samePixels && second ? "PASS" : "CHECK");
            check(samePixels && second, "sky eye: the picture and the game's later dispatch as without the measuring");
        }
        // The grid's shader dispatched again for its other map (a paraboloid, its switch row 1, as ACE's three a frame):
        // that dispatch isn't a grid of rays; the grid stays the left eye's.
        {
            SkyOpts so;
            so.paraboloid = true;
            const SkyRun run = sky_run(r, uneven, &left, kGridW, so);
            const bool ok = run.line.find("2 dispatch(es) a frame count, 1 of its rays") != std::string::npos &&
                            run.line.find("it is the left eye's") != std::string::npos;
            std::printf("d3d12 multiview gate sky eye paraboloid beside: \"%s\" -> %s\n", run.line.c_str(),
                        ok ? "PASS" : "CHECK");
            check(ok, "sky eye: the shader's other map (its switch row on) not taken for the grid");
        }
        // A grid whose map is a buffer through a root UAV: its size isn't known, and the line says that.
        {
            SkyOpts so;
            so.bufferMap = true;
            const SkyRun run = sky_run(r, uneven, &left, kGridW, so);
            const bool ok = run.line.find("its map's size isn't known") != std::string::npos &&
                            run.line.find("taken as the left eye's") != std::string::npos;
            std::printf("d3d12 multiview gate sky eye map size unknown: \"%s\" -> %s\n", run.line.c_str(),
                        ok ? "PASS" : "CHECK");
            check(ok, "sky eye: a grid's map of unknown size said as such");
        }
    }
    check(errors("sky eye") == 0, "sky eye: no debug layer error copying the rows");
    if (partC) {
        const uint64_t copies = mv::sky_eye_copies_for_tests();
        std::printf("d3d12 multiview gate sky eye log on: copies of ours %llu -> %s\n",
                    static_cast<unsigned long long>(copies), copies > 0 ? "PASS" : "CHECK");
        check(copies > 0, "sky eye: with the key on its rows are copied");
    }
    mv::set_sky_eye_log(false);
    mv::set_stages(0, true);
}

}  // namespace mv12test
