// The live tile fix and the live tile wipe through the real hooks on WARP: a forward+ renderer's tile lists written by
// a compute pass at the live share, read by a stereo material in the eyes and in the focus views.
#include "multiview/screen_tiles_run.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/logic_pure.h"

namespace mv12test {

namespace {

// Each frame: per eye, a tile list's writer (8 x 8 threads a 16-pixel tile, 16 words a tile, its row stride a float the
// rules leave at the launch size, as a game's tile count) writes word 0 of tile (x, y) as x | y << 6 | (its dimension
// / 16) << 12 | (height / 16) << 18 | eye << 24 | 1 << 25; dimension and pixel offset are ruled (x, y by the share), its
// groups cut to the region. A leftover of a larger grid holds that grid's dimension: never the value the live grid
// would write. A stereo material reads its tile's word as a forward+ scene shader does (pixel - offset, the right
// eye's half width off, / 16, tile(y) x stride + tile(x), the eye's list by bit 31) and draws it.
constexpr char kWriterCs[] = R"(
cbuffer C : register(b0) { float4 pad[2]; float2 tileCount; uint eye; uint pad1; uint2 dimension; uint2 offset; };
RWStructuredBuffer<uint> tiles : register(u0);
[numthreads(8, 8, 1)] void main(uint3 g : SV_GroupID, uint gi : SV_GroupIndex) {
    const uint first = (uint(tileCount.x) * g.y + g.x) << 4;
    const uint word = g.x | g.y << 6 | (dimension.x / 16) << 12 | (dimension.y / 16) << 18 | eye << 24 | 1u << 25;
    if (gi < 16) tiles[first + gi] = gi == 0 ? word : 0u;
})";
constexpr char kStereoQuadVs[] = R"(
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
O main(uint id : SV_VertexID, uint inst : SV_InstanceID) {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    O o;
    o.pos = float4(p.x * 4 - 2, 2 - p.y * 4, 0.5, 1);  // (past the eye: a focus box over its edge drawn too)
    o.vp = inst & 1;
    return o;
})";
constexpr char kMaterialPs[] = R"(
cbuffer Frame : register(b0) { float4 screenOffset; float4 eye; uint4 lists; uint4 tiles; };
ByteAddressBuffer bindless[] : register(t0, space1);
float4 main(float4 pos : SV_Position) : SV_Target {
    uint x = uint(pos.x) - uint(screenOffset.x);
    const uint py = uint(pos.y), half = uint(eye.z);
    const bool right = x >= half;
    x -= right ? half : 0;
    const uint entry = ((uint(floor(float(py >> 4))) * tiles.x + uint(floor(float(x >> 4)))) << 4) |
                       (right ? 0x80000000u : 0u);
    const uint list = (entry & 0x80000000u) ? lists.y : lists.x;
    const uint word = bindless[NonUniformResourceIndex(list)].Load((entry & 0x7fffffffu) * 4);
    return float4(word & 0xfff, word >> 12, 0, 1);
})";
// The float form, as a single view's scene shader: one draw an eye, its own offset and list.
constexpr char kQuadVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    return float4(p.x * 4 - 2, 2 - p.y * 4, 0.5, 1);
})";
constexpr char kMaterialFloatPs[] = R"(
cbuffer Frame : register(b0) { float4 screenOffset; float4 eye; uint4 lists; uint4 tiles; };
ByteAddressBuffer bindless[] : register(t0, space1);
float4 main(float4 pos : SV_Position) : SV_Target {
    const float2 t = floor((float2(uint(pos.x), uint(pos.y)) - screenOffset.xy) * 0.0625);
    const uint entry = (uint(t.y) * tiles.x + uint(t.x)) << 4;
    const uint word = bindless[NonUniformResourceIndex(lists.x)].Load(entry * 4);
    return float4(word & 0xfff, word >> 12, 0, 1);
})";

// Each line printed, and appended to the file SIM_QVFR_TILE_REPORT names (when set: a passing test's lines are
// otherwise only in ctest's own log).
template <typename... A>
void say(const char* format, A... a) {
    std::printf(format, a...);
    char path[512] = {};
    FILE* f = nullptr;
    if (GetEnvironmentVariableA("SIM_QVFR_TILE_REPORT", path, sizeof(path)) && path[0] && !fopen_s(&f, path, "a") &&
        f) {
        std::fprintf(f, format, a...);
        std::fclose(f);
    }
}

constexpr UINT kTilesX = kEye / 16, kTiles = kTilesX * kTilesX, kWords = kTiles * 16;
constexpr UINT kListIndex = 400;  // the eyes' lists at 400, 401 in the heap

uint32_t word_of(uint32_t x, uint32_t y, uint32_t w, uint32_t h, int eye) {
    return x | y << 6 | (w / 16) << 12 | (h / 16) << 18 | static_cast<uint32_t>(eye) << 24 | 1u << 25;
}

}  // namespace

TileRun screen_tile_run(Run& r, const std::function<int(const char*)>& errors, const TileCase& tc) {
    TileRun out;
    mv::set_post_chain(false);
    mv::set_focus_aa_for_tests(false, 0);
    mv::set_stages(mv::kStagePost | mv::kStagePerEye, false);
    mv::set_screen_masks(false);
    // (focus textures allowed in both homes: the density decides; slice 1 live needs every stereo draw split, focus
    // culling's mode 2: the eyes by their own call, the focus views by the flag twin)
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    if (!tc.focusTextures) mv::set_focus_cull(2, 0);
    mv::set_live_tile_fix(tc.fix);
    mv::set_live_tile_wipe(tc.wipe);
    std::string err;
    const std::vector<std::wstring> vsArgs{L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"},
        psArgs{L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"},
        csArgs{L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto cs = dxil::compile_hlsl(kWriterCs, csArgs, &err),
               vs = dxil::compile_hlsl(tc.floatForm ? kQuadVs : kStereoQuadVs, vsArgs, &err),
               ps = dxil::compile_hlsl(tc.floatForm ? kMaterialFloatPs : kMaterialPs, psArgs, &err);
    if (cs.empty() || vs.empty() || ps.empty()) {
        say("     tiles: compile failed: %s\n", err.c_str());
        return out;
    }
    // The writer's root: its constants and its list as root descriptors. The material's: its constants, the lists
    // through an unbounded table (space 1), as a bindless scene shader's.
    D3D12_ROOT_PARAMETER wp[2] = {};
    wp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    wp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const auto wBlob = serialize({2, wp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const D3D12_DESCRIPTOR_RANGE bindless{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0};
    D3D12_ROOT_PARAMETER mp[2] = {};
    mp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    mp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    mp[1].DescriptorTable = {1, &bindless};
    mp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto mBlob = serialize({2, mp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> wRoot, mRoot;
    r.device->CreateRootSignature(0, wBlob.data(), wBlob.size(), IID_PPV_ARGS(&wRoot));
    r.device->CreateRootSignature(0, mBlob.data(), mBlob.size(), IID_PPV_ARGS(&mRoot));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = wRoot.Get();
    cd.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> writer, material;
    // (live eyes on before the pipelines: the writer's bytecode is kept with its rules, as in a game started with it)
    mv::live_eyes_for_tests(true);
    const uint64_t csHash = mv::live_hash(cs.data(), cs.size()), psHash = mv::live_hash(ps.data(), ps.size());
    auto rule = [](uint32_t stage, uint64_t shader, uint32_t rows, uint32_t row, uint32_t comps, uint8_t op,
                   uint8_t type) {
        mv::LiveRule l;
        l.stage = stage, l.shader = shader, l.rows = rows, l.row = row, l.components = comps, l.op = op, l.type = type;
        return l;
    };
    // (the writer's dimension and offset by the share, x and y; the material's half width by the x share, as a
    // scene's eyeHalfWidthPixels: the tile count, the stride, left as the game wrote them)
    mv::set_live_constants({rule(mv::kLiveStageCs, csHash, 4, 3, 1 | 4, mv::kLiveScaleX, mv::kLiveUint),
                            rule(mv::kLiveStageCs, csHash, 4, 3, 2 | 8, mv::kLiveScaleY, mv::kLiveUint),
                            tc.floatForm  // (the float form's offset, e x the eye's width, by the x share)
                                ? rule(mv::kLiveStagePs, psHash, 4, 0, 1, mv::kLiveScaleX, mv::kLiveFloat)
                                : rule(mv::kLiveStagePs, psHash, 4, 1, 4, mv::kLiveScaleX, mv::kLiveFloat)});
    mv::live_eyes_settle(1);
    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&writer));
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = mRoot.Get();
        d.VS = {vs.data(), vs.size()};
        d.PS = {ps.data(), ps.size()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;
        const uint64_t twins0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused);
        r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&material));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!tc.floatForm &&  // (a per-eye pipeline's twin is made at its first draw, not here)
               mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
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
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> colour, cb, lists[2];
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colour));
    const D3D12_RESOURCE_DESC ld{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 kWords * 4,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    for (auto& l : lists)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&l));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    {
        uint32_t* w = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&w));
        std::memset(w, 0, 1536);
        for (int e = 0; e < 2; ++e) {  // the writer's per eye, at 256 x e: rows 2 (tileCount, eye), 3 (dim, offset)
            uint32_t* c = w + 64 * e;
            const float count = static_cast<float>(kTilesX);
            std::memcpy(c + 8, &count, 4);
            std::memcpy(c + 9, &count, 4);
            c[10] = static_cast<uint32_t>(e);
            c[12] = kEye, c[13] = kEye, c[14] = e * kEye, c[15] = 0;
        }
        float* f = reinterpret_cast<float*>(w + 128);  // the material's, at 512: offset 0, eye.z the half width
        f[4] = 1, f[6] = static_cast<float>(kEye);
        w[128 + 8] = kListIndex, w[128 + 9] = kListIndex + 1, w[128 + 12] = kTilesX;
        for (int e = 0; e < 2; ++e) {  // (the float form's, one an eye at 768 + 256 x e: its offset and list)
            uint32_t* c = w + 192 + 64 * e;
            const float offset = static_cast<float>(e * kEye);
            std::memcpy(c, &offset, 4);
            c[8] = kListIndex + static_cast<uint32_t>(e), c[12] = kTilesX;
        }
        cb->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> heap, rtvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1024,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (int e = 0; e < 2; ++e) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Buffer.NumElements = kWords;
        sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
        at.ptr += SIZE_T{kListIndex + static_cast<UINT>(e)} * inc;
        r.device->CreateShaderResourceView(lists[e].Get(), &sv, at);
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateRenderTargetView(colour.Get(), nullptr, rtv);
    // (part 0: one list; 1: the writer's list alone, 2: the material's alone)
    auto record = [&](int part) {
        ID3D12GraphicsCommandList* l = r.list.Get();
        r.allocator->Reset();
        l->Reset(r.allocator.Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heap.Get()};
        l->SetDescriptorHeaps(1, hs);
        const float clear[4] = {-1, -1, -1, -1};
        if (part != 1) l->ClearRenderTargetView(rtv, clear, 0, nullptr);
        D3D12_RESOURCE_BARRIER b[2] = {};
        for (int e = 0; e < 2; ++e)
            b[e].Transition = {lists[e].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        auto submit = [&] {
            l->Close();
            ID3D12CommandList* ls[] = {l};
            r.queue->ExecuteCommandLists(1, ls);
            r.wait();
        };
        if (part != 2) {
            l->SetPipelineState(writer.Get());
            l->SetComputeRootSignature(wRoot.Get());
            for (int e = 0; e < 2; ++e) {
                l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
                l->SetComputeRootUnorderedAccessView(1, lists[e]->GetGPUVirtualAddress());
                l->Dispatch(kTilesX, kTilesX, 1);
            }
            if (part == 1) return submit();
        }
        l->ResourceBarrier(2, b);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->SetPipelineState(material.Get());
        l->SetGraphicsRootSignature(mRoot.Get());
        l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 512);
        l->SetGraphicsRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                     {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        const D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        if (tc.floatForm) {
            for (int e = 0; e < 2; ++e) {
                l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 768 + 256 * e);
                l->RSSetViewports(1, &v[e]);
                l->RSSetScissorRects(1, &sc[e]);
                l->DrawInstanced(6, 1, 0, 0);
            }
        } else {
            l->RSSetViewports(2, v);
            l->RSSetScissorRects(2, sc);
            l->DrawInstanced(6, 2, 0, 0);
        }
        for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        l->ResourceBarrier(2, b);
        submit();
    };
    mv::Geometry g;
    g.box = 0.5;
    out.focusWrong = out.eyesWrong = out.leftoverReads = out.emptyReads = 0;
    // One frame's focus views (slice 1, or the colour's focus texture) against the live grid's tile at each pixel's
    // eye position as the twin maps it, and the eyes against their own live tiles.
    auto measure = [&] {
        const mv::LiveEyesState st = mv::live_eyes_state();
        out.liveW = st.liveW ? st.liveW : kEye;
        out.liveH = st.liveH ? st.liveH : kEye;
        mv::Geometry used = g;
        used.eyeW = used.eyeH = kEye;
        mv::focus_size(used, tc.density, 0);
        UINT sw = kAtlasW;
        std::vector<float> s1;
        out.inTextures = mv::focus_texture_of(colour.Get()) != nullptr;
        if (out.inTextures) {
            uint32_t fw = 0, fh = 0;
            mv::focus_textures_size(fw, fh);
            if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(colour.Get()); t && fw) {
                UINT w = 0, h = 0;
                const std::vector<uint8_t> bytes = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                s1.resize(bytes.size() / 4);
                std::memcpy(s1.data(), bytes.data(), bytes.size());
                used.focusW = fw, used.focusH = fh, used.capped = false, used.companion = true;
                sw = w;
            }
        } else {
            s1 = read_slice(r, colour.Get(), 1);
        }
        const std::vector<float> s0 = read_slice(r, colour.Get(), 0);
        float rr[mv::kRows * 4];
        mv::remap_rows(used, true, rr);
        const bool live = out.liveW < kEye || out.liveH < kEye;
        if (s1.size() < size_t(sw) * used.focusH * 4 || !used.focusW) {
            out.focusWrong = -1;
            return;
        }
        for (int e = 0; e < 2; ++e) {
            const float* m = rr + 8 + 8 * e;
            for (UINT y = 0; y < used.focusH; ++y)
                for (UINT x = 0; x < used.focusW; ++x) {
                    const UINT ax = e * used.focusW + x;
                    // (the mapped position as the twin maps it, fp32; its live tile taken exactly: floor(p x live /
                    // launch / 16) in double)
                    const float mx = m[2] + (static_cast<float>(ax) + 0.5f - m[0]) * m[4],
                                my = m[3] + (static_cast<float>(y) + 0.5f - m[1]) * m[5];
                    const double px = static_cast<double>(mx) - static_cast<double>(e) * kEye, py = my;
                    const float* p = &s1[(y * sw + ax) * 4];
                    const uint32_t got = static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 12;
                    if (px < 0 || py < 0 || px >= kEye || py >= kEye) {  // (a box over the eye's edge)
                        // (outside: never a leftover, never an emptied entry; at the launch size whatever the
                        // game's own code reads there)
                        if (live) out.outsideBad += got == 0 || (got >> 12 & 63) != out.liveW / 16 ? 1 : 0;
                        ++out.outside;
                        continue;
                    }
                    const uint32_t tx = static_cast<uint32_t>(std::floor(px * out.liveW / kEye)) >> 4,
                                   ty = static_cast<uint32_t>(std::floor(py * out.liveH / kEye)) >> 4;
                    const uint32_t want = word_of(tx, ty, out.liveW, out.liveH, e);
                    out.focusWrong += got == want ? 0 : 1;
                    out.emptyReads += got == 0 ? 1 : 0;
                    out.leftoverReads += live && got && ((got >> 12 & 63) != out.liveW / 16) ? 1 : 0;
                    ++out.pixels;
                }
        }
        for (int e = 0; e < 2; ++e)  // the eyes: each live pixel its own live tile
            for (UINT y = 0; y < out.liveH; ++y)
                for (UINT x = 0; x < out.liveW; ++x) {
                    const float* p = &s0[(y * kAtlasW + e * out.liveW + x) * 4];
                    const uint32_t got = static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 12;
                    out.eyesWrong += got == word_of(x >> 4, y >> 4, out.liveW, out.liveH, e) ? 0 : 1;
                }
    };
    auto frames = [&](int n, bool moving, int measured) {
        for (int f = 0; f < n; ++f) {
            if (moving) {  // (the gaze moving: the box centre changes every frame, the box kept inside the eye)
                const float t = 0.01f * static_cast<float>(f % 5);
                for (int e = 0; e < 2; ++e)
                    for (int c = 0; c < 2; ++c)
                        g.centre[e][c] = tc.centre[c] + (tc.centre[c] > 0 ? -t : t) * (e ? 1.0f : 0.5f);
            }
            if (tc.split) record(1);
            mv::frame_from(g, tc.density, 0);
            record(tc.split ? 2 : 0);
            if (f >= n - measured) measure();
        }
    };
    g.centre[0][0] = g.centre[1][0] = tc.centre[0];
    g.centre[0][1] = g.centre[1][1] = tc.centre[1];
    frames(16, false, 0);  // (the twin made, the launch size's lists written whole: the leftovers of what follows)
    if (tc.from > 0) {     // (a step: a larger live grid's entries left behind as well)
        mv::set_eye_region(tc.from, tc.from);
        frames(16, false, 0);
    }
    mv::set_eye_region(tc.share, tc.share);
    frames(20, false, 0);
    frames(12, true, 4);  // (measured on the last four, each at its own box)
    g.centre[0][0] = g.centre[1][0] = tc.centre[0];
    g.centre[0][1] = g.centre[1][1] = tc.centre[1];
    frames(3, false, 1);
    const mv::LiveEyesState st = mv::live_eyes_state();
    out.liveOn = st.hold == 0 && (tc.share >= 1 || (st.liveW && st.liveW < st.launchW));
    char when[64];
    std::snprintf(when, sizeof(when), "screen tiles %.2f%s%s%s", tc.share, tc.focusTextures ? " focus textures" : "",
                  tc.fix ? "" : " fix off", tc.wipe ? " wipe" : "");
    out.errors = errors(when);
    mv::set_eye_region(1, 1);
    frames(4, false, 0);
    mv::set_live_constants({});
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
    mv::set_live_tile_fix(true);
    mv::set_live_tile_wipe(false);
    if (!tc.focusTextures) mv::set_focus_cull(0, 0);
    {
        mv::set_focus_textures(false);
        mv::focus_textures_settle_ms(500);
        mv::Geometry g0;
        g0.box = 0.25;
        mv::frame_from(g0, 4.0, 0);  // (the set let go)
    }
    return out;
}

void screen_tile_checks(Run& r, const std::function<int(const char*)>& errors) {
    // Every share asked (a 64-pixel eye's region in whole 16-pixel blocks: 64, 48, 32, 16), both eyes, both homes
    // (slice 1 at density 2, focus textures at 3), the box at the eyes' bottom right (its launch tiles past any smaller
    // grid) and at the centre, the gaze moving; and two steps down (a larger live grid's entries left behind too).
    // The box over the eye's right and bottom edge (0.8, -0.8: half of it outside); the float form (one draw an
    // eye: a per-eye twin) at four shares.
    struct One {
        double share, from;
        float x, y;
        bool floatForm;
    };
    std::vector<One> cases;
    for (const double share : {1.0, 0.75, 0.69, 0.59, 0.5, 0.26})
        for (const auto& c : {std::pair<float, float>{0.45f, -0.45f}, std::pair<float, float>{0.0f, 0.0f}})
            cases.push_back({share, 0, c.first, c.second, false});
    cases.push_back({0.5, 0.75, 0.45f, -0.45f, false});
    cases.push_back({0.26, 0.59, 0.45f, -0.45f, false});
    for (const double share : {1.0, 0.5, 0.26}) cases.push_back({share, 0, 0.8f, -0.8f, false});
    for (const double share : {1.0, 0.75, 0.5, 0.26}) cases.push_back({share, 0, 0.45f, -0.45f, true});
    cases.push_back({0.5, 0, 0.8f, -0.8f, true});
    int atOne = 0, half = 0;  // (share 1 right without the fix too, among the every-other cases; their count)
    for (size_t ci = 0; ci < cases.size(); ci += 2) atOne += cases[ci].share >= 1 ? 2 : 0, half += 2;
    const int all = 2 * static_cast<int>(cases.size());
    struct Sum {
        int bad = 0, leftovers = 0, empties = 0, live = 1, homes[2] = {}, outside = 0, outsideBad = 0;
    };
    // (the controls and the wipe on every other case: the full set once, with the fix, within the test's time)
    auto runs = [&](bool fix, bool wipe, bool every) {
        Sum s;
        for (const bool home : {false, true})
            for (size_t ci = 0; ci < cases.size(); ++ci) {
                const One& c = cases[ci];
                if (!every && ci % 2) continue;
                TileCase tc;
                tc.share = c.share, tc.from = c.from, tc.focusTextures = home, tc.density = home ? 3.0 : 2.0;
                tc.fix = fix, tc.wipe = wipe, tc.centre[0] = c.x, tc.centre[1] = c.y, tc.floatForm = c.floatForm;
                const TileRun t = screen_tile_run(r, errors, tc);
                say("     tiles: %s (%s), %s, share %.2f%s (live %ux%u), box at %.2f %.2f, fix %d wipe %d: live=%d, "
                    "focus wrong=%d of %u (leftover reads %d, empty %d; past the eye %d, no live entry %d), eyes "
                    "wrong=%d, errors=%d\n",
                    home ? "density 3" : "density 2, split", t.inTextures ? "focus textures" : "slice 1",
                    c.floatForm ? "float form" : "integer form", c.share, c.from > 0 ? " after a step" : "", t.liveW,
                    t.liveH, c.x, c.y, fix ? 1 : 0, wipe ? 1 : 0, t.liveOn ? 1 : 0, t.focusWrong, t.pixels,
                    t.leftoverReads, t.emptyReads, t.outside, t.outsideBad, t.eyesWrong, t.errors);
                s.bad += t.focusWrong == 0 && t.eyesWrong == 0 && t.errors == 0 && t.pixels ? 0 : 1;
                s.leftovers += t.leftoverReads;
                s.empties += t.emptyReads;
                s.live &= t.liveOn ? 1 : 0;
                s.outside += t.outside;
                s.outsideBad += t.outsideBad;
                s.homes[t.inTextures ? 1 : 0] += 1;
            }
        return s;
    };
    const Sum on = runs(true, false, true);
    const bool ok = on.bad == 0 && on.leftovers == 0 && on.live && on.homes[0] > 0 && on.homes[1] > 0 &&
                    on.outside > 0 && on.outsideBad == 0;
    say("d3d12 multiview gate screen tiles live: focus views read the exact live tile at every share, both homes, "
        "both forms, three boxes (one over the edge), two steps, the gaze moving: runs wrong=%d of %d, leftover "
        "reads=%d, past the eye %d of which no live entry %d, all live=%d, runs in slice 1 %d, in focus textures %d -> "
        "%s\n",
        on.bad, all, on.leftovers, on.outside, on.outsideBad, on.live, on.homes[0], on.homes[1],
        ok ? "PASS" : "CHECK (see the lines above)");
    const int offLines0 = log_count_here("live tile fix: in force: off (ace_multiview_live_tile_fix=0");
    const Sum off = runs(false, false, false);
    const int offLines = log_count_here("live tile fix: in force: off (ace_multiview_live_tile_fix=0") - offLines0;
    const bool offFails = off.bad == half - atOne && off.leftovers > 0 && offLines > 0;
    say("d3d12 multiview gate screen tiles live control: ace_multiview_live_tile_fix=0, runs wrong=%d of %d (the %d at "
        "share 1 right), leftover reads=%d, off lines=%d -> %s\n",
        off.bad, half, atOne, off.leftovers, offLines, offFails ? "FAIL as it must" : "CHECK");
    check(ok, "screen tiles: live, the focus views read the eyes' tile lists where the live grid wrote them");
    check(offFails, "screen tiles: the key at 0 reads the launch layout's tiles (leftovers among them) and says so");
    // The wipe: with the fix the picture stays (no emptied entry read); without it the leftovers read are now empty.
    const int found0 = log_count_here("live tile wipe: cs "), set0 = log_count_here("tile(s) a list set to 0");
    const Sum wiped = runs(true, true, false);
    const Sum bare = runs(false, true, false);
    const int found = log_count_here("live tile wipe: cs ") - found0,
              set = log_count_here("tile(s) a list set to 0") - set0;
    const bool wOk = wiped.bad == 0 && wiped.empties == 0 && wiped.live && found > 0 && set > 0;
    say("d3d12 multiview gate screen tiles wipe: fix on, wipe on: runs wrong=%d of %d, empty reads=%d, writer "
        "lines=%d, "
        "wipe lines=%d -> %s\n",
        wiped.bad, half, wiped.empties, found, set, wOk ? "PASS" : "CHECK");
    say("d3d12 multiview gate screen tiles wipe control: fix off, wipe on: empty reads=%d, leftover reads=%d -> %s\n",
        bare.empties, bare.leftovers, bare.empties > 0 && bare.leftovers == 0 ? "FAIL as it must" : "CHECK");
    check(wOk, "screen tiles: the wipe leaves the fixed picture as it was");
    check(bare.empties > 0 && bare.leftovers == 0, "screen tiles: without the fix the wiped entries show");
    // A resize's mixed frame (evidence, no fix): the writer's list recorded before the frame() that publishes a new
    // share, the material's after it: its focus draws at the new share while the tile lists were written at the
    // old, told once the run ends. Control: the same split lists with no resize: no line.
    {
        const int lines0 = log_count("d3d12 multiview: live share: ");
        const int named0 = log_count("focus draw(s) at 32x32 while the eyes were drawn at 48x48, for 1 frame(s)");
        TileCase tc;
        tc.share = 0.5, tc.from = 0.75, tc.split = true;
        tc.centre[0] = 0.45f, tc.centre[1] = -0.45f;
        const TileRun t = screen_tile_run(r, errors, tc);
        const int lines = log_count("d3d12 multiview: live share: ") - lines0,
                  named =
                      log_count("focus draw(s) at 32x32 while the eyes were drawn at 48x48, for 1 frame(s)") - named0;
        TileCase still = tc;
        still.share = 1, still.from = 0;
        const int stillLines0 = log_count("d3d12 multiview: live share: ");
        const TileRun s = screen_tile_run(r, errors, still);
        const int stillLines = log_count("d3d12 multiview: live share: ") - stillLines0;
        const bool mixedOk = named == 1 && lines >= 2 && t.errors == 0 && t.liveOn;
        say("d3d12 multiview gate live share mixed frame: split lists, steps 64 -> 48 -> 32 -> 64: lines=%d, the 48 "
            "-> 32 step's line=%d (%s), errors=%d -> %s\n",
            lines, named, log_last("d3d12 multiview: live share: ").c_str(), t.errors, mixedOk ? "PASS" : "CHECK");
        say("d3d12 multiview gate live share mixed frame control: split lists, no resize: lines=%d, errors=%d -> %s\n",
            stillLines, s.errors, stillLines == 0 ? "FAIL as it must" : "CHECK (told without a resize)");
        check(mixedOk, "live share: a resize's mixed frame told (focus draws at the new share, tiles at the old)");
        check(stillLines == 0 && s.errors == 0, "live share: no line without a resize");
    }
    if (!ok || !wOk || !offFails) {
        say("     log: %s\n", log_last_here("live tile").c_str());
        say("     log: %s\n", log_last_here("live eyes:").c_str());
    }
}

}  // namespace mv12test
