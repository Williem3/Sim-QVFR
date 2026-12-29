// Offline check of the sky eye fix's shapes (engine/dxil_sky.h): stand-in shaders compiled here in the shapes a sky
// that reads a shared ray grid takes (a compute pass writing origin + id.x dx + id.y dy normalized, with a branch of
// another projection beside it; a stereo vertex shader whose eyes pick their view and projection rows by a branch or a
// select on SV_InstanceID & 1 and that writes its eye's screen UV; a pixel shader sampling at that UV), never a game's
// own shaders. Each shape must be found with its rows, and each near miss refused with a reason.
//
//   sim_qvfr_tests dxil_rewrite_sky_test
//   sim_qvfr_tests dxil_rewrite_sky_test --dis <cs.txt> <vs.txt> <ps.txt>   (local only: a game's disassembled grid
//                  writer, sky vertex and pixel shaders read as the service reads them; never in the repository)
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/d3d12_multiview.h"
#include "engine/dxil_rewrite.h"
#include "engine/multiview/logic_sky_eye.h"
#include "engine/dxil_sky.h"
#include "test_util.h"

namespace dxil = simqvfr::dxil;
namespace mv = simqvfr::mv12;
using Microsoft::WRL::ComPtr;

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace {

// The grid: rows 0 origin, 2 dx, 3 dy (1 a position, 5.x a paraboloid switch: another ray beside it).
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
    ray = normalize(ray);
    map[id.xy] = float4(ray * 0.5 + 0.5, 1);
})";
// Near misses: the ray from the UV (id / size) and not normalized.
constexpr char kGridUvCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 dx; float p2; float3 dy; float size; };
RWTexture2D<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const float2 uv = float2(id.xy) / size;
    map[id.xy] = float4(normalize(origin + uv.x * dx + uv.y * dy), 1);
})";
constexpr char kGridRawCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 dx; float p2; float3 dy; float size; };
RWTexture2D<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    map[id.xy] = float4(origin + float(id.x) * dx + float(id.y) * dy, 1);
})";

// The stereo sky: the left eye's view rows 5-8 and projection 13-16, the right eye's 106-109 and 110-113 (as a
// renderPassData of ACE's layout), picked by a branch (`branchy`) or as the compiler likes; clip z constant.
std::string sky_vs(bool branchy, const char* uvY) {
    std::string s = R"(
cbuffer Pass : register(b1) { float4 pad0[5]; float4 viewL[4]; float4 pad1[4]; float4 projL[4]; float4 pad2[89];
                              float4 viewR[4]; float4 projR[4]; };
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; float3 dir : TEXCOORD2; float2 uv : TEXCOORD0; };
O main(float3 p : POSITION, uint inst : SV_InstanceID) {
    float4 V[4], P[4];
    )";
    s += branchy ? "[branch] " : "";
    s += R"(if ((inst & 1) == 0) { V = viewL; P = projL; } else { V = viewR; P = projR; }
    float v[4];
    for (int k = 0; k < 4; ++k) v[k] = p.x * V[k].x + p.y * V[k].y + p.z * V[k].z;
    const float cx = v[0] * P[0].x + v[1] * P[0].y + v[2] * P[0].z + v[3] * P[0].w;
    const float cy = v[0] * P[1].x + v[1] * P[1].y + v[2] * P[1].z + v[3] * P[1].w;
    const float cw = v[0] * P[3].x + v[1] * P[3].y + v[2] * P[3].z + v[3] * P[3].w;
    O o;
    o.pos = float4(cx, cy, 1e-6 * cw, cw);
    o.vp = inst & 1;
    o.dir = p;
    o.uv = float2(cx / cw * 0.5 + 0.5, )";
    s += uvY;
    s += R"();
    return o;
})";
    return s;
}
constexpr char kSkyPs[] = R"(
cbuffer Pass : register(b1) { float4 pad[89]; uint4 idx; };
Texture2D<float4> maps[] : register(t0, space1);
SamplerState s : register(s1);
float4 main(float4 pos : SV_Position, nointerpolation uint vp : SV_ViewportArrayIndex, float3 dir : TEXCOORD2,
           float2 uv : TEXCOORD0) : SV_Target {
    return maps[NonUniformResourceIndex(idx.y)].Sample(s, uv) + 0.5 * maps[NonUniformResourceIndex(idx.x)].Sample(s, uv)
           + maps[NonUniformResourceIndex(idx.z)].SampleLevel(s, uv * 2, 0) + float4(dir, 0);
})";
constexpr char kOtherPs[] = R"(
Texture2D<float4> map : register(t0);
SamplerState s : register(s1);
float4 main(float4 pos : SV_Position, nointerpolation uint vp : SV_ViewportArrayIndex, float3 dir : TEXCOORD2,
           float2 uv : TEXCOORD0) : SV_Target {
    return map.Sample(s, uv * 0.5 + 0.25) + float4(dir, 0);
})";

// The WARP draw's sky: one map at the eye's UV, its value the direction (the input layout as the stereo VS's).
constexpr char kSkyPs1[] = R"(
Texture2D<float4> map : register(t0);
SamplerState s : register(s1);
float4 main(float4 pos : SV_Position, nointerpolation uint vp : SV_ViewportArrayIndex, float3 dir : TEXCOORD2,
            float2 uv : TEXCOORD0) : SV_Target {
    return float4(map.Sample(s, uv).xyz, 1);
})";

// A WARP device, queue and list.
struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0;
    bool make() {
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter> warp;
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp))) &&
               SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) &&
               SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))) &&
               SUCCEEDED(list->Close()) &&
               SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    void run() {
        list->Close();
        ID3D12CommandList* ls[] = {list.Get()};
        queue->ExecuteCommandLists(1, ls);
        queue->Signal(fence.Get(), ++value);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, e);
        WaitForSingleObject(e, INFINITE);
        CloseHandle(e);
    }
};

std::string ir_of(const std::string& source, const wchar_t* profile) {
    std::string err;
    const std::vector<uint8_t> c = dxil::compile_hlsl(source, {L"-T", profile, L"-E", L"main"}, &err);
    if (c.empty()) {
        std::printf("note compile failed: %s\n", err.c_str());
        return {};
    }
    return dxil::disassemble(c.data(), c.size());
}

void grid_checks() {
    for (const wchar_t* sm : {L"cs_6_0", L"cs_6_6"}) {
        const dxil::RayGridShape g = dxil::ray_grid_shape(ir_of(kGridCs, sm)),
                                 uv = dxil::ray_grid_shape(ir_of(kGridUvCs, sm)),
                                 raw = dxil::ray_grid_shape(ir_of(kGridRawCs, sm));
        const bool ok = g.found && g.cbSpace == 0 && g.cbReg == 1 && g.originRow == 0 && g.dxRow == 2 && g.dyRow == 3;
        std::printf("dxil sky gate grid %ls: found %d (cb space%u b%u rows %d %d %d)%s%s -> %s\n", sm, g.found,
                    g.cbSpace, g.cbReg, g.originRow, g.dxRow, g.dyRow, g.found ? "" : ": ",
                    g.found ? "" : g.why.c_str(), ok ? "PASS" : "CHECK");
        const bool refused = !uv.found && !raw.found && !uv.why.empty() && !raw.why.empty();
        std::printf("dxil sky gate grid %ls control: a ray by the UV \"%s\", not normalized \"%s\" -> %s\n", sm,
                    uv.why.c_str(), raw.why.c_str(), refused ? "FAIL as it must" : "CHECK");
        check(ok, "sky: a ray grid's writer found with its rows");
        check(refused, "sky: a grid by UV, or of rays not normalized, refused");
    }
}

void eye_checks() {
    for (const wchar_t* sm : {L"vs_6_0", L"vs_6_6"})
        for (const bool branchy : {true, false}) {
            const dxil::EyeUvShape u = dxil::eye_uv_shape(ir_of(sky_vs(branchy, "0.5 - cy / cw * 0.5"), sm));
            const bool rows = u.view[0][0] == 5 && u.view[0][1] == 6 && u.view[0][2] == 7 && u.view[0][3] == 8 &&
                              u.proj[0][0] == 13 && u.proj[0][1] == 14 && u.proj[0][2] == 16 && u.view[1][0] == 106 &&
                              u.view[1][3] == 109 && u.proj[1][0] == 110 && u.proj[1][1] == 111 && u.proj[1][2] == 113;
            const bool ok =
                u.found && u.name == "TEXCOORD" && u.cbReg == 1 && rows && u.eyeOrder == "from SV_InstanceID & 1";
            std::printf(
                "dxil sky gate eye uv %ls %s: found %d (%s at %d.%d comps %d %d, b%u, left view %d-%d proj %d %d %d, "
                "right view %d-%d proj %d %d %d, %s)%s%s -> %s\n",
                sm, branchy ? "branch" : "as compiled", u.found, u.name.c_str(), u.row, u.col, u.compX, u.compY,
                u.cbReg, u.view[0][0], u.view[0][3], u.proj[0][0], u.proj[0][1], u.proj[0][2], u.view[1][0],
                u.view[1][3], u.proj[1][0], u.proj[1][1], u.proj[1][2], u.eyeOrder.c_str(), u.found ? "" : ": ",
                u.found ? "" : u.why.c_str(), ok ? "PASS" : "CHECK");
            check(ok, "sky: the eye's screen UV output found with both eyes' rows");
            if (!branchy) continue;
            const std::string ps = ir_of(kSkyPs, sm[3] == L'6' && sm[5] == L'6' ? L"ps_6_6" : L"ps_6_0"),
                              other = ir_of(kOtherPs, L"ps_6_0");
            const dxil::EyeUvSamples at = dxil::eye_uv_reads(ps, u), none = dxil::eye_uv_reads(other, u);
            std::printf(
                "dxil sky gate eye uv samples %ls: at the UV %zu (other uses %d), a shader reading it moved %zu "
                "-> %s\n",
                sm, at.lines.size(), at.otherUses, none.lines.size(),
                at.lines.size() == 2 && none.lines.empty() ? "PASS" : "CHECK");
            check(at.lines.size() == 2 && none.lines.empty(), "sky: only the samples at exactly the eye's UV");
        }
    // Controls: a UV whose y runs up (another convention), and no UV at all, refused with their reasons.
    const dxil::EyeUvShape up = dxil::eye_uv_shape(ir_of(sky_vs(true, "cy / cw * 0.5 + 0.5"), L"vs_6_0"));
    const dxil::EyeUvShape noUv = dxil::eye_uv_shape(ir_of(sky_vs(true, "0.5"), L"vs_6_0"));
    const bool refused = !up.found && !noUv.found && up.why.find("another convention") != std::string::npos;
    std::printf("dxil sky gate eye uv control: y up \"%s\", no UV \"%s\" -> %s\n", up.why.c_str(), noUv.why.c_str(),
                refused ? "FAIL as it must" : "CHECK");
    check(refused, "sky: a UV of another convention, or none, refused");
}

#include "dxil_rewrite_sky_warp.inl"

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc > 2 && std::strcmp(argv[1], "--dis-scan") == 0) {  // (local only: a folder of a game's disassemblies)
        auto text = [](const std::filesystem::path& path) {
            std::ifstream f(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), {});
        };
        std::vector<std::pair<std::string, dxil::EyeUvShape>> vsShapes;
        std::vector<std::pair<std::string, std::string>> pss;
        int vsN = 0, csN = 0, grids = 0;
        for (const auto& e : std::filesystem::directory_iterator(argv[2])) {
            const std::string t = text(e.path()), name = e.path().stem().string().substr(0, 8);
            if (t.find("; Vertex Shader") != std::string::npos) {
                ++vsN;
                const dxil::EyeUvShape u = dxil::eye_uv_shape(t);
                if (u.found) vsShapes.push_back({name, u});
            } else if (t.find("; Pixel Shader") != std::string::npos) {
                pss.push_back({name, t});
            } else if (t.find("@dx.op.threadId.i32") != std::string::npos) {
                ++csN;
                const dxil::RayGridShape g = dxil::ray_grid_shape(t);
                if (g.found)
                    std::printf("grid writer cs %s: rows %d/%d/%d, switch %d row %d.%d rays when zero %d\n",
                                name.c_str(), g.originRow, g.dxRow, g.dyRow, g.switched, g.switchRow, g.switchComp,
                                g.rayWhenZero),
                        ++grids;
            }
        }
        std::printf("vertex shaders %d, with the eye's screen UV %zu; pixel shaders %zu; compute %d, grid writers %d\n",
                    vsN, vsShapes.size(), pss.size(), csN, grids);
        for (const auto& [n, u] : vsShapes)
            std::printf(
                "  vs %s: %s at %d.%d comps %d %d, b%u, left view %d proj %d %d %d, right view %d proj %d %d %d\n",
                n.c_str(), u.name.c_str(), u.row, u.col, u.compX, u.compY, u.cbReg, u.view[0][0], u.proj[0][0],
                u.proj[0][1], u.proj[0][2], u.view[1][0], u.proj[1][0], u.proj[1][1], u.proj[1][2]);
        if (vsShapes.empty()) return 0;
        int matched = 0;
        for (const auto& [n, t] : pss) {
            const dxil::EyeUvSamples at = dxil::eye_uv_reads(t, vsShapes[0].second);
            if (at.lines.empty()) continue;
            ++matched;
            std::string src;
            for (const dxil::EyeUvSource& o : dxil::eye_uv_sources(t, vsShapes[0].second)) {
                char one[96];
                std::snprintf(one, sizeof(one), " [%s%s t%u space%u%s b%u row %d.%d]", o.known ? "" : "untraced ",
                              o.bindless ? "bindless" : "table", o.srvReg, o.srvSpace, o.bindless ? " index" : "",
                              o.cbReg, o.row, o.comp);
                src += one;
            }
            std::printf("  ps %s: %zu sample(s) at the eye's UV, %d other use(s):%s\n", n.c_str(), at.lines.size(),
                        at.otherUses, src.c_str());
        }
        std::printf("pixel shaders sampling at the eye's UV (the first shape's register): %d\n", matched);
        return 0;
    }
    if (argc > 4 && std::strcmp(argv[1], "--dis") == 0) {
        auto text = [](const char* path) {
            std::ifstream f(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), {});
        };
        const dxil::RayGridShape g = dxil::ray_grid_shape(text(argv[2]));
        const dxil::EyeUvShape u = dxil::eye_uv_shape(text(argv[3]));
        const dxil::EyeUvSamples at = dxil::eye_uv_reads(text(argv[4]), u);
        std::printf("grid: found %d cb space%u b%u rows %d %d %d %s\n", g.found, g.cbSpace, g.cbReg, g.originRow,
                    g.dxRow, g.dyRow, g.why.c_str());
        std::printf(
            "eye uv: found %d %s at %d.%d comps %d %d b%u space%u left view %d %d %d %d proj %d %d %d right view "
            "%d %d %d %d proj %d %d %d (%s) %s\n",
            u.found, u.name.c_str(), u.row, u.col, u.compX, u.compY, u.cbReg, u.cbSpace, u.view[0][0], u.view[0][1],
            u.view[0][2], u.view[0][3], u.proj[0][0], u.proj[0][1], u.proj[0][2], u.view[1][0], u.view[1][1],
            u.view[1][2], u.view[1][3], u.proj[1][0], u.proj[1][1], u.proj[1][2], u.eyeOrder.c_str(), u.why.c_str());
        std::printf("samples at the uv: %zu (other uses %d)\n", at.lines.size(), at.otherUses);
        return 0;
    }
    if (!dxil::dxc_load().compiler) {
        std::puts("note no dxcompiler.dll (SIM_QVFR_DXC_DIR or the Windows SDK): skipped");
        return test_result();
    }
    grid_checks();
    eye_checks();
    mv::set_sky_eye_fix(true);  // (as at launch: the twins carry the sky rule)
    sky_warp_checks();
    sky_cache_checks();
    return test_result();
}
