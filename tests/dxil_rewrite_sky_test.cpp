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
#include "engine/multiview/fog_ticket.h"
#include "engine/multiview/native_fog.h"
#include "engine/periphery_mip.h"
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
    ray = normalize(ray);
    map[id.xy] = float4(ray * 0.5 + 0.5, 1);
})";
// Near misses: the ray from the UV (id / size) and not normalized.
constexpr char kGridUvCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 gridDx; float p2; float3 dy; float size; };
RWTexture2D<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const float2 uv = float2(id.xy) / size;
    map[id.xy] = float4(normalize(origin + uv.x * gridDx + uv.y * dy), 1);
})";
constexpr char kGridRawCs[] = R"(
cbuffer S : register(b1) { float3 origin; float p0; float3 gridDx; float p2; float3 dy; float size; };
RWTexture2D<float4> map : register(u1);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    map[id.xy] = float4(origin + float(id.x) * gridDx + float(id.y) * dy, 1);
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

void ticket_checks() {
    int list = 0;
    const fog_ticket::Proof writer{&list, 4, 3, 7, 9, true};
    const fog_ticket::Slot slot{4, 7, 9, 393693};
    int reader = 0, queue = 0, other = 0;
    check(writer.precedes(&reader, &queue, &list, &queue, 4, 3) &&
              !writer.precedes(&reader, &queue, &list, &other, 4, 3) &&
              !writer.precedes(&reader, &queue, &list, &queue, 4, 2) &&
              !writer.precedes(&reader, &queue, &list, &queue, 3, 3) &&
              !writer.precedes(&reader, &queue, &other, &queue, 4, 3) &&
              !writer.precedes(&list, &queue, &list, &queue, 4, 3),
          "only the exact earlier recording on the reader's queue qualifies, never a same-list write");
    for (int mask = 0; mask < 16; ++mask)
        check(slot.eligible(writer, 4, (mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0, (mask & 8) != 0) ==
                  (mask == 15),
              "volume ticket requires direct queue, writer first, exact reader and fresh descriptors");
    for (int field = 0; field < 8; ++field) {
        auto proof = writer;
        auto candidate = slot;
        switch (field) {
            case 0:
                proof.list = nullptr;
                break;
            case 1:
                --proof.frame;
                break;
            case 2:
                proof.gen = 0;
                break;
            case 3:
                ++proof.heap;
                break;
            case 4:
                --proof.born;
                break;
            case 5:
                proof.complete = false;
                break;
            case 6:
                candidate.index = 393694;
                break;
            case 7:
                ++candidate.frame;
                break;
        }
        check(!candidate.eligible(proof, 4, true, true, true, true), "incomplete or mismatched scatter stays disabled");
    }
    using fog_ticket::Copy;
    fog_ticket::Lane lanes[2]{};
    check(fog_ticket::acquire(lanes, 0, &reader, 6, slot) == 0 && fog_ticket::acquire(lanes, 0, &other, 7, slot) == 1 &&
              fog_ticket::acquire(lanes, 0, &list, 8, slot) == UINT32_MAX,
          "volume: full private ring leaves new readers on the ordinary constants");
    check(lanes[0].prepare(&reader, 6, true) == Copy::Enable && lanes[1].prepare(&other, 7, false) == Copy::Original &&
              lanes[0].prepare(&reader, 6, true) == Copy::Replay && lanes[1].prepare(&other, 7, true) == Copy::Replay,
          "volume: a late unqualified reader and duplicate submissions cannot reuse the first enable");
    lanes[0].until = 9;
    lanes[0].reset(&reader, 7);
    check(!lanes[0].reusable(10), "volume: a different recording cannot release the row");
    lanes[0].reset(&reader, 6);
    check(!lanes[0].reusable(8) && !lanes[0].reusable(UINT64_MAX) &&
              fog_ticket::acquire(lanes, 9, &reader, 8, slot) == 0 &&
              lanes[0].prepare(&reader, 6, true) == Copy::Unowned && !lanes[0].ticket.sealed,
          "volume: reset requires fence completion, stale generations cannot touch another recording");
    lanes[0].until = UINT64_MAX;
    lanes[0].reset(&reader, 8);
    check(!lanes[0].reusable(10), "a failed private signal quarantines the recording");
    for (int flags = 0; flags < 32; ++flags)
        check(fog_ticket::owner_allows(&queue, flags & 1 ? &queue : &other, flags & 2, flags & 4, flags & 8,
                                       flags & 16) == (flags == 31),
              "only a fresh, unique, first writer on the owner direct queue can activate the grid");
    check(fog_ticket::owner_allows(nullptr, &queue, true, true, true, true) &&
              !fog_ticket::owner_allows(nullptr, nullptr, true, true, true, true),
          "only a real writer queue can claim ownership");
    check(!fog_ticket::readable(0, 0, false) && !fog_ticket::readable(9, 8, false) &&
              !fog_ticket::readable(9, UINT64_MAX, false) && !fog_ticket::readable(9, 9, true) &&
              fog_ticket::readable(9, 9, false),
          "sample requires a completed, unreplayed submission");
    uint32_t copied[16];
    for (auto& v : copied) v = 393693;
    fog_ticket::private_sky(copied, 17);
    for (unsigned i = 0; i < 16; ++i)
        check(copied[i] == ((i & 4) ? UINT32_MAX : (i == 1 ? 17u : 0u)),
              "private rows discard stale sky pairs and default to native");
    uint32_t cursor = 0;
    check(fog_ticket::take_prefix(cursor, 2) == 2 && cursor == 2 && fog_ticket::take_prefix(cursor, 5) == 3 &&
              cursor == 5 && fog_ticket::take_prefix(cursor, 5) == 0,
          "failed ahead fence never causes a second execution of a submitted prefix");
    check(fog_ticket::private_barrier(2, 2) && !fog_ticket::private_barrier(3, 2) &&
              fog_ticket::private_barrier(4, 2) && !fog_ticket::private_barrier(1, UINT32_MAX),
          "ahead lookup skips only the two inserted barriers");
    auto high = slot, ultra = slot;
    ultra.index = 393695;
    check(!high.eligible(writer, 5, true, true, true, true) && ultra.eligible(writer, 4, true, true, true, true),
          "either private SRV is allowed only within its own frame");
    check(!high.seal(false) && !high.seal(true), "a rejected ticket cannot be revived");
    check(ultra.seal(true) && !ultra.seal(true) && !ultra.seal(false), "a slot publishes at most once");
}

void volume_checks() {
    namespace fog = simqvfr::mv12::fog_native;
    fog::Producer p[2] = {{9, 9, 31, -.16862f}, {10, 10, 32, .16862f}};
    fog::Candidate l{31, 56, 10, 13}, rightCandidate{32, 62, 11, 14};
    check(fog::match(p, l, rightCandidate, 15), "native grid from paired injections and reads");
    check(!fog::match(p, rightCandidate, l, 15) && !fog::match(p, l, l, 15), "reversed and duplicate map rejected");
    check(!fog::match(p, l, rightCandidate, 14), "view rewritten after capture rejected");
    auto stale = rightCandidate;
    stale.born = 14;
    check(!fog::match(p, l, stale, 16) && !fog::same(rightCandidate, stale), "recycled resource rejected");
    stale = rightCandidate;
    stale.written++;
    check(!fog::same(rightCandidate, stale), "recycled descriptor rejected");
    p[0].center = 0;
    check(!fog::match(p, l, rightCandidate, 15), "ambiguous eye rejected");
    p[0].center = -.16862f;
    p[1].integrated = 9;
    check(!fog::match(p, l, rightCandidate, 15), "history from wrong producer rejected");
    check(fog::taps(0xcf5ed7caabed752cull) == 3 && fog::taps(0) == 0, "verified multi-tap reader only");

    const auto vs = dxil::compile_hlsl(sky_vs(true, "0.5 - cy / cw * 0.5"), {L"-T", L"vs_6_0", L"-E", L"main"});
    const D3D12_SHADER_BYTECODE vb{vs.data(), vs.size()};
    std::string input = R"(cbuffer A:register(b0){int4 k[96];}
cbuffer B:register(b1){uint4 idx[99];}
Texture2D<float4> base:register(t0);
Texture3D<float4> vol[]:register(t0,space2);
SamplerState s:register(s0);
float4 main(float4 p:SV_Position,uint view:SV_ViewportArrayIndex):SV_Target{
float2 u=(p.xy-asfloat(idx[98].xy))/asfloat(idx[98].zw);
float a=saturate(log2(p.w)*k[95].z);
uint j=idx[90].w;
return base.SampleLevel(s,u,0)+vol[NonUniformResourceIndex(j<131072?j:1)].SampleLevel(s,float3(u,a),0);
})";
    const std::wstring cache = temp_path((L"mv12-volume-cache-" + std::to_wstring(GetCurrentProcessId())).c_str());
    mv::sky_own_launch_for_tests(1);
    for (int control = 0; control < 2; ++control) {
        if (control) input.replace(input.find("idx[90]"), 7, "idx[89]");
        const auto ps = dxil::compile_hlsl(input, {L"-T", L"ps_6_5", L"-E", L"main"});
        check(!ps.empty(), "volume fixture compiled");
        const D3D12_SHADER_BYTECODE pb{ps.data(), ps.size()};
        for (int eyes = 1; eyes <= 2; ++eyes) {
            dxil::Options o;
            o.transform = dxil::Transform::kPixelFocusToEye;
            o.firstFocusViewport = eyes;
            o.volumeTaps = 1;
            auto r = dxil::rewrite(ps.data(), ps.size(), o);
            if (!control && eyes == 2) {
                check(r.validated, "native volume DXIL passed the validator");
                const auto probeIr = dxil::disassemble(r.container.data(), r.container.size());
                check(probeIr.find("fogprobe") != std::string::npos && probeIr.find("fogvoxel") != std::string::npos &&
                          probeIr.find("fcmp oge float %sq.fogalpha") != std::string::npos &&
                          probeIr.find("select i1 %sq.foguse") != std::string::npos &&
                          probeIr.find("and i1 %sq.foguse") != std::string::npos,
                      "native descriptor and atlas U survive when the private grid remains unwritten");
                auto raw = dxil::disassemble(ps.data(), ps.size());
                auto tap = raw.find(", i32 90)");
                auto end = raw.rfind(" = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(");
                if (tap == std::string::npos || end == std::string::npos || end <= tap) {
                    check(false, "volume fixture shape");
                    continue;
                }
                auto begin = raw.rfind('\n', raw.rfind(" = icmp ult i32 ", end)) + 1;
                const auto block = raw.substr(begin, raw.find('\n', end) - begin + 1);
                auto copy = [&](const char* prefix) {
                    std::string replica = block;
                    for (size_t at = 0; at < block.size();) {
                        size_t marker = block.find(" = ", at);
                        if (marker == std::string::npos) break;
                        const size_t first = block.find('%', at);
                        if (first == std::string::npos || first > marker) break;
                        std::string key = block.substr(first, marker - first);
                        std::string name = std::string(prefix) + key.substr(1);
                        for (size_t q = 0; (q = replica.find(key, q)) != std::string::npos; q += name.size()) {
                            replica.replace(q, key.size(), name);
                        }
                        at = block.find('\n', marker) + 1;
                        if (!at) break;
                    }
                    return replica;
                };
                raw.insert(begin, copy("%testA") + copy("%testB"));
                o.volumeTaps = 3;
                auto triple = dxil::transform_ir(raw, o);
                size_t count = 0;
                for (size_t i = 0; (i = triple.ir.find("float %sq.fogout", i)) != std::string::npos; ++i) ++count;
                check(triple.error.empty() && triple.volumeRead && count == 3,
                      "all three native volume lookups rewritten together");
                o.volumeTaps = 1;
                check(!dxil::transform_ir(raw, o).volumeRead, "unexpected tap count keeps all original lookups");
            }

            const std::string ir = dxil::disassemble(r.container.data(), r.container.size());
            check(!r.container.empty() && r.volumeRead == (!control && eyes == 2) &&
                      (ir.find("sq.fogout") != std::string::npos) == (!control && eyes == 2) &&
                      (ir.find("sq.fogsrv") != std::string::npos) == (!control && eyes == 2),
                  "volume sample match and adjacent index refusal");
        }
        auto make = [&] {
            return mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache, false, false, true, false);
        };
        mv::set_volume_game(false);
        auto other = make();
        mv::set_volume_game(true);
        auto first = make(), second = make();
        std::printf("volume gate control %d non-ACE %d first %d cached %d hit %d refused %s\n", control,
                    other.volumeRead, first.volumeRead, second.volumeRead, second.fromCache, first.why.c_str());
        check(!other.volumeRead && !first.fromCache && !first.ps.empty() && !first.volumeRead && second.fromCache &&
                  second.volumeRead == first.volumeRead,
              "unqualified shader stays unchanged even from disk");
    }
    mv::set_volume_game(false);
    mv::sky_own_launch_for_tests(0);
}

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
    ticket_checks();
    volume_checks();
    return test_result();
}
