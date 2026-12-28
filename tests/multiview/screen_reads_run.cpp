// The live mask fix's screen reads (dxil Options::screenReads) through the real hooks on WARP: a stereo material reads
// the eyes' scene behind it (a texture by its index in the frame's constants, not a room) as water and glass do, at
// pos / size minus a refraction offset, at a select of the refracted and the plain UV, and at pos / size. The texture
// holds each texel's own coordinates: a read tells which texel it took.
#include "multiview/screen_reads_run.h"
#include "multiview/dlss_root_logic.h"
#include "multiview/logic_pure.h"

namespace mv12test {

namespace {

constexpr char kStereoQuadVs[] = R"(
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
O main(uint id : SV_VertexID, uint inst : SV_InstanceID) {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    O o;
    o.pos = float4(p.x * 4 - 2, 2 - p.y * 4, 0.5, 1);
    o.vp = inst & 1;
    return o;
})";
// (the texel read as x + 256 y; the offset read's offset past the right eye's edge and across the eyes' seam, the
// select's back to the plain UV where its refracted one leaves the screen)
constexpr char kMaterialPs[] = R"(
cbuffer Frame : register(b0) { float4 pad0[3]; float4 screen; float4 refr; uint4 idx; };
Texture2D<float4> bindless[] : register(t0, space1);
SamplerState s : register(s0);
SamplerState trilinear : register(s1);
float code(float4 t) { return t.x + t.y * 256.0; }
float4 main(float4 pos : SV_Position) : SV_Target {
    const float2 uv = pos.xy / screen.xy;
    const float a = code(bindless[NonUniformResourceIndex(idx.x)].SampleLevel(s, uv - refr.xy, 0));
    float2 r = uv - refr.zw;
    if (any(r <= 0) || any(r >= 1)) r = uv;
    const float b = code(bindless[NonUniformResourceIndex(idx.y)].SampleLevel(s, r, 0));
    const float c = code(bindless[NonUniformResourceIndex(idx.x)].SampleLevel(s, uv, 0));
    const float d = bindless[NonUniformResourceIndex(idx.z)].SampleLevel(trilinear, uv - refr.xy, 1.5).x;
    return float4(a, b, c, d);
})";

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

constexpr UINT kSceneIndex = 600;  // the eyes' scene in the heap at 600 (and 601: a second index to it); 602 mips
constexpr float kBent[2] = {0.2f, -0.12f};
constexpr UINT kMips = 3;

// The texel a read at UV (u, v) over the whole target takes, the eyes packed into the region's (lw, lh) of (T, H):
// at the launch size's UV x the share, held to the region's first and last texels. At the launch size (lw = T / 2)
// the sampler's own: clamped, or wrapped.
uint32_t want_texel(double u, double v, uint32_t lw, uint32_t lh, uint32_t T, uint32_t H, bool wrap) {
    const double L = 2.0 * lw, sx = L / T, sy = static_cast<double>(lh) / H;
    double x = std::clamp(std::floor(u * sx * T), 0.0, L - 1), y = std::clamp(std::floor(v * sy * H), 0.0, lh - 1.0);
    if (wrap && 2 * lw == T && lh == H)
        x = std::floor((u - std::floor(u)) * T), y = std::floor((v - std::floor(v)) * H);
    return static_cast<uint32_t>(x) + 256 * static_cast<uint32_t>(y);
}
// Too near a texel's edge (or the region's clamp point) for fp32 against double to tell.
bool near_edge(double u, double v, uint32_t lw, uint32_t lh, uint32_t T, uint32_t H) {
    const double fx = u * (2.0 * lw / T) * T, fy = v * (static_cast<double>(lh) / H) * H;
    auto close = [](double t) { return std::fabs(t - std::round(t)) < 1e-3; };
    return close(fx) || close(fy) || close(fx + 0.5) || close(fy + 0.5);
}

}  // namespace

ReadRun screen_read_run(Run& r, const std::function<int(const char*)>& errors, const ReadCase& rc) {
    ReadRun out;
    mv::set_post_chain(false);
    mv::set_focus_aa_for_tests(false, 0);
    mv::set_stages(mv::kStagePost | mv::kStagePerEye, false);
    mv::set_screen_masks(rc.masks);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    if (!rc.focusTextures) mv::set_focus_cull(2, 0);
    mv::set_live_read_fix(rc.fix);
    mv::set_live_mask_fix(rc.maskFix);
    std::string err;
    const std::vector<std::wstring> vsArgs{L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"},
        psArgs{L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto vs = dxil::compile_hlsl(kStereoQuadVs, vsArgs, &err), ps = dxil::compile_hlsl(kMaterialPs, psArgs, &err);
    if (vs.empty() || ps.empty()) {
        say("     reads: compile failed: %s\n", err.c_str());
        return out;
    }
    const D3D12_DESCRIPTOR_RANGE bindless{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0};
    D3D12_ROOT_PARAMETER mp[2] = {};
    mp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    mp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    mp[1].DescriptorTable = {1, &bindless};
    mp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC point{};
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    point.AddressU = point.AddressV = point.AddressW =
        rc.wrap ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    point.MaxLOD = D3D12_FLOAT32_MAX;
    point.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samplers[2] = {point, point};
    samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplers[1].ShaderRegister = 1;
    const auto mBlob = serialize({2, mp, 2, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const float kOffset[2] = {rc.wrap ? 0.15f : -0.15f, rc.wrap ? 0.1f : -0.1f};
    ComPtr<ID3D12RootSignature> mRoot;
    r.device->CreateRootSignature(0, mBlob.data(), mBlob.size(), IID_PPV_ARGS(&mRoot));
    ComPtr<ID3D12PipelineState> material;
    mv::live_eyes_for_tests(true);
    const uint64_t psHash = mv::live_hash(ps.data(), ps.size());
    mv::LiveRule rule;  // (a rule for the material, as a scene shader has one: its constants kept as they are)
    rule.stage = mv::kLiveStagePs, rule.shader = psHash, rule.rows = 6, rule.op = mv::kLiveKeep;
    mv::set_live_constants({rule});
    mv::live_eyes_settle(1);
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
        while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // The eyes' scene (not a render target: no room), each texel its own coordinates; the colour target (a room).
    const ComPtr<ID3D12Resource> scene =
        make_filled(r, DXGI_FORMAT_R32G32B32A32_FLOAT, kAtlasW, kEye, 16, [](UINT x, UINT y, uint8_t* p) {
            const float v[4] = {static_cast<float>(x), static_cast<float>(y), 0, 1};
            std::memcpy(p, v, sizeof(v));
        });
    {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {scene.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* ls[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, ls);
        r.wait();
    }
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
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> colour, cb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colour));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    {
        uint32_t* w = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&w));
        std::memset(w, 0, 256);
        float* f = reinterpret_cast<float*>(w);
        f[12] = float(kAtlasW), f[13] = float(kEye);  // screen: the target's launch size, as a game's row 38
        f[16] = kOffset[0], f[17] = kOffset[1], f[18] = kBent[0], f[19] = kBent[1];
        w[20] = kSceneIndex, w[21] = kSceneIndex + 1, w[22] = kSceneIndex + 2;
        cb->Unmap(0, nullptr);
    }
    // The mip read's texture: 1 inside the region at each mip, 0 outside (filled again once the region is known).
    ComPtr<ID3D12Resource> mips, mipUp;
    {
        const D3D12_RESOURCE_DESC md{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                     0,
                                     kAtlasW,
                                     kEye,
                                     1,
                                     kMips,
                                     DXGI_FORMAT_R32_FLOAT,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                     D3D12_RESOURCE_FLAG_NONE};
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                          nullptr, IID_PPV_ARGS(&mips));
    }
    auto fill_mips = [&](uint32_t lw, uint32_t lh) {
        const D3D12_RESOURCE_DESC md = mips->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[kMips];
        UINT rowsN[kMips];
        UINT64 rowBytes[kMips], total = 0;
        r.device->GetCopyableFootprints(&md, 0, kMips, 0, fp, rowsN, rowBytes, &total);
        const D3D12_RESOURCE_DESC ud{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     total,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        mipUp.Reset();
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&mipUp));
        uint8_t* m = nullptr;
        mipUp->Map(0, nullptr, reinterpret_cast<void**>(&m));
        for (UINT k = 0; k < kMips; ++k)
            for (UINT y = 0; y < fp[k].Footprint.Height; ++y)
                for (UINT x = 0; x < fp[k].Footprint.Width; ++x) {
                    const float v = x < (2 * lw >> k) && y < (lh >> k) ? 1.0f : 0.0f;
                    std::memcpy(m + fp[k].Offset + size_t(y) * fp[k].Footprint.RowPitch + size_t(x) * 4, &v, 4);
                }
        mipUp->Unmap(0, nullptr);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {mips.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COPY_DEST};
        r.list->ResourceBarrier(1, &b);
        for (UINT k = 0; k < kMips; ++k) {
            D3D12_TEXTURE_COPY_LOCATION dst{mips.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                src{mipUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.SubresourceIndex = k;
            src.PlacedFootprint = fp[k];
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* ls[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, ls);
        r.wait();
    };
    fill_mips(kEye, kEye);
    ComPtr<ID3D12DescriptorHeap> heap, rtvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1024,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = 0; i < 2; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
        at.ptr += SIZE_T{kSceneIndex + i} * inc;
        r.device->CreateShaderResourceView(scene.Get(), &sv, at);
    }
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = kMips;
        D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
        at.ptr += SIZE_T{kSceneIndex + 2} * inc;
        r.device->CreateShaderResourceView(mips.Get(), &sv, at);
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateRenderTargetView(colour.Get(), nullptr, rtv);
    auto record = [&] {
        ID3D12GraphicsCommandList* l = r.list.Get();
        r.allocator->Reset();
        l->Reset(r.allocator.Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heap.Get()};
        l->SetDescriptorHeaps(1, hs);
        const float clear[4] = {-1, -1, -1, -1};
        l->ClearRenderTargetView(rtv, clear, 0, nullptr);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->SetPipelineState(material.Get());
        l->SetGraphicsRootSignature(mRoot.Get());
        l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
        l->SetGraphicsRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                     {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        const D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        l->RSSetViewports(2, v);
        l->RSSetScissorRects(2, sc);
        l->DrawInstanced(6, 2, 0, 0);
        l->Close();
        ID3D12CommandList* ls[] = {l};
        r.queue->ExecuteCommandLists(1, ls);
        r.wait();
    };
    mv::Geometry g;
    g.box = 0.5;
    for (int& w : out.wrong) w = 0;
    out.eyesWrong = out.outside = out.mipWrong = 0;
    // One frame's focus views against the texel the launch size's eye shows at each pixel's eye position, packed into
    // the live region (double), and the live eyes against the game's own read at their packed pixel.
    auto measure = [&] {
        const mv::LiveEyesState st = mv::live_eyes_state();
        out.liveW = st.liveW ? st.liveW : kEye;
        out.liveH = st.liveH ? st.liveH : kEye;
        mv::Geometry used = g;
        used.eyeW = used.eyeH = kEye;
        mv::focus_size(used, rc.density, 0);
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
        if (s1.size() < size_t(sw) * used.focusH * 4 || !used.focusW) {
            out.wrong[0] = -1;
            return;
        }
        for (int e = 0; e < 2; ++e) {
            const float* m = rr + 8 + 8 * e;
            for (UINT y = 0; y < used.focusH; ++y)
                for (UINT x = 0; x < used.focusW; ++x) {
                    const UINT ax = e * used.focusW + x;
                    // (the mapped position as the twin maps it, fp32; the rest in double)
                    const float mx = m[2] + (static_cast<float>(ax) + 0.5f - m[0]) * m[4],
                                my = m[3] + (static_cast<float>(y) + 0.5f - m[1]) * m[5];
                    const double u = static_cast<double>(mx) / kAtlasW, v = static_cast<double>(my) / kEye;
                    if (mx < e * float(kEye) || mx >= (e + 1) * float(kEye) || my < 0 || my >= float(kEye)) {
                        ++out.outside;  // (a box past the eye's edge: what the game's code reads there)
                        continue;
                    }
                    const double ua = u - kOffset[0], va = v - kOffset[1];
                    double ub = u - kBent[0], vb = v - kBent[1];
                    const bool bentNear = std::fabs(ub) < 1e-5 || std::fabs(vb) < 1e-5 || std::fabs(ub - 1) < 1e-5 ||
                                          std::fabs(vb - 1) < 1e-5;
                    if (ub <= 0 || vb <= 0 || ub >= 1 || vb >= 1) ub = u, vb = v;
                    if (bentNear || near_edge(ua, va, out.liveW, out.liveH, kAtlasW, kEye) ||
                        near_edge(ub, vb, out.liveW, out.liveH, kAtlasW, kEye) ||
                        near_edge(u, v, out.liveW, out.liveH, kAtlasW, kEye)) {
                        ++out.edge;
                        continue;
                    }
                    const float* p = &s1[(y * sw + ax) * 4];
                    const uint32_t want[3] = {want_texel(ua, va, out.liveW, out.liveH, kAtlasW, kEye, rc.wrap),
                                              want_texel(ub, vb, out.liveW, out.liveH, kAtlasW, kEye, rc.wrap),
                                              want_texel(u, v, out.liveW, out.liveH, kAtlasW, kEye, rc.wrap)};
                    for (int k = 0; k < 3; ++k) out.wrong[k] += static_cast<uint32_t>(p[k]) == want[k] ? 0 : 1;
                    out.mipWrong += std::fabs(p[3] - 1.0f) < 1e-4f ? 0 : 1;
                    {  // (within a mip-2 texel of an edge of the region: x 4 texels of mip 0)
                        const double L = 2.0 * out.liveW, X = ua * L, Y = va * out.liveH;
                        out.mipEdge += X > L - 4 || Y > out.liveH - 4.0 || X < 4 || Y < 4 ? 1 : 0;
                        // (the scaled UV wrapped over the whole target instead: a texel outside the region)
                        const double wx = ua * L / kAtlasW, wy = va * out.liveH / kEye;
                        out.lowerTold += rc.wrap && out.liveW < kEye && (wx < 0 || wy < 0) ? 1 : 0;
                    }
                    out.past += ua >= 1 || va >= 1 || ua < 0 || va < 0 ? 1 : 0;
                    out.across += (ua >= 0.5) != (e == 1) ? 1 : 0;
                    ++out.pixels;
                }
        }
        // The eyes: each live pixel the game's own read at its packed pixel (no live term), as at the launch size.
        for (int e = 0; e < 2; ++e)
            for (UINT y = 0; y < out.liveH; ++y)
                for (UINT x = 0; x < out.liveW; ++x) {
                    const UINT px = e * out.liveW + x;
                    const double u = (px + 0.5) / kAtlasW, v = (y + 0.5) / kEye;
                    const double ua = u - kOffset[0], va = v - kOffset[1];
                    double ub = u - kBent[0], vb = v - kBent[1];
                    if (ub <= 0 || vb <= 0 || ub >= 1 || vb >= 1) ub = u, vb = v;
                    const float* p = &s0[(y * kAtlasW + px) * 4];
                    const uint32_t want[3] = {want_texel(ua, va, kEye, kEye, kAtlasW, kEye, rc.wrap),
                                              want_texel(ub, vb, kEye, kEye, kAtlasW, kEye, rc.wrap),
                                              want_texel(u, v, kEye, kEye, kAtlasW, kEye, rc.wrap)};
                    for (int k = 0; k < 3; ++k) out.eyesWrong += static_cast<uint32_t>(p[k]) == want[k] ? 0 : 1;
                }
    };
    auto frames = [&](int n, bool moving, int measured) {
        for (int f = 0; f < n; ++f) {
            if (moving) {  // (the gaze moving: the box centre changes every frame, the box kept inside the eye)
                const float t = 0.01f * static_cast<float>(f % 5);
                for (int e = 0; e < 2; ++e)
                    for (int c = 0; c < 2; ++c)
                        g.centre[e][c] = rc.centre[c] + (rc.centre[c] > 0 ? -t : t) * (e ? 1.0f : 0.5f);
            }
            mv::frame_from(g, rc.density, 0);
            record();
            if (f >= n - measured) measure();
        }
    };
    g.centre[0][0] = g.centre[1][0] = rc.centre[0];
    g.centre[0][1] = g.centre[1][1] = rc.centre[1];
    frames(16, false, 0);
    mv::set_eye_region(rc.share, rc.share);
    frames(20, false, 0);
    {  // (the mip read's texture 1 inside the region now drawn, 0 outside)
        const mv::LiveEyesState ls = mv::live_eyes_state();
        fill_mips(ls.liveW ? ls.liveW : kEye, ls.liveH ? ls.liveH : kEye);
    }
    frames(12, true, 4);  // (measured on the last four, each at its own box)
    const mv::LiveEyesState st = mv::live_eyes_state();
    out.liveOn = st.hold == 0 && (rc.share >= 1 || (st.liveW && st.liveW < st.launchW));
    char when[64];
    std::snprintf(when, sizeof(when), "screen reads %.2f%s%s%s", rc.share, rc.focusTextures ? " focus textures" : "",
                  rc.fix ? "" : " read fix off", rc.wrap ? " wrap" : "");
    out.errors = errors(when);
    mv::set_eye_region(1, 1);
    frames(4, false, 0);
    mv::set_live_constants({});
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
    mv::set_live_mask_fix(true);
    mv::set_live_read_fix(true);
    mv::set_screen_masks(false);
    if (!rc.focusTextures) mv::set_focus_cull(0, 0);
    {
        mv::set_focus_textures(false);
        mv::focus_textures_settle_ms(500);
        mv::Geometry g0;
        g0.box = 0.25;
        mv::frame_from(g0, 4.0, 0);  // (the set let go)
    }
    return out;
}

void screen_read_checks(Run& r, const std::function<int(const char*)>& errors) {
    // Every share (a 64-pixel eye's region: 64 down to 16), both eyes, both homes (slice 1 at density 2, focus
    // textures at 3), the box at the bottom right (reads past the region's edge and across the eyes' seam) and at
    // the top left, the gaze moving.
    struct One {
        double share;
        float x, y;
    };
    std::vector<One> cases;
    for (const double share : {1.0, 0.75, 0.59, 0.5, 0.26})
        for (const auto& c : {std::pair<float, float>{0.45f, -0.45f}, std::pair<float, float>{-0.45f, 0.45f}})
            cases.push_back({share, c.first, c.second});
    struct Sum {
        int bad = 0, live = 1, homes[2] = {}, wrong[3] = {}, past = 0, across = 0, runs = 0, liveRuns = 0;
        int mipWrong = 0, mipEdge = 0, lowerTold = 0;
    };
    auto runs = [&](bool fix, bool every, bool wrap) {
        Sum s;
        for (const bool home : {false, true})
            for (size_t ci = 0; ci < cases.size(); ++ci) {
                const One& c = cases[ci];
                if (!every && ci % 2) continue;
                ReadCase rc;
                rc.share = c.share, rc.focusTextures = home, rc.density = home ? 3.0 : 2.0, rc.fix = fix;
                rc.centre[0] = c.x, rc.centre[1] = c.y, rc.wrap = wrap;
                const ReadRun t = screen_read_run(r, errors, rc);
                say("     reads: %s (%s), %s, share %.2f (live %ux%u), box at %.2f %.2f, fix %d: live=%d, focus pixels "
                    "%u (left out at a texel edge %u, past the eye %d): wrong offset %d, select %d, plain %d, mip %d "
                    "(past the region %d, across the seam %d, at a mip-2 edge %d, held from below %d); eyes wrong=%d, "
                    "errors=%d\n",
                    home ? "density 3" : "density 2, split", t.inTextures ? "focus textures" : "slice 1",
                    wrap ? "wrap" : "clamp", c.share, t.liveW, t.liveH, c.x, c.y, fix ? 1 : 0, t.liveOn ? 1 : 0,
                    t.pixels, t.edge, t.outside, t.wrong[0], t.wrong[1], t.wrong[2], t.mipWrong, t.past, t.across,
                    t.mipEdge, t.lowerTold, t.eyesWrong, t.errors);
                const bool runOk = t.wrong[0] == 0 && t.wrong[1] == 0 && t.wrong[2] == 0 && t.mipWrong == 0 &&
                                   t.eyesWrong == 0 && t.errors == 0 && t.pixels > 0 && t.edge * 3 < t.pixels;
                s.mipWrong += std::max(t.mipWrong, 0);
                s.mipEdge += t.mipEdge;
                s.lowerTold += t.lowerTold;
                s.bad += runOk ? 0 : 1;
                s.live &= t.liveOn ? 1 : 0;
                s.homes[t.inTextures ? 1 : 0] += 1;
                for (int k = 0; k < 3; ++k) s.wrong[k] += std::max(t.wrong[k], 0);
                s.past += t.past;
                s.across += t.across;
                ++s.runs;
                s.liveRuns += c.share < 1 ? 1 : 0;
            }
        return s;
    };
    // (the twin's line from its worker: any thread's, and the first twelve of a session only)
    const Sum on = runs(true, true, false);
    const int said = log_count("screen read(s) by an index at the live share for the focus views");
    const bool ok =
        on.bad == 0 && on.live && on.homes[0] > 0 && on.homes[1] > 0 && on.past > 0 && on.across > 0 && said > 0;
    say("d3d12 multiview gate screen reads live: the focus views' offset, select and plain reads by an index at the "
        "launch size's texel packed into the region, every share, both homes, both eyes, two boxes, the gaze moving: "
        "runs wrong=%d of %d, past the region %d, across the seam %d, all live=%d, runs in slice 1 %d, in focus "
        "textures %d, twins' rewritten lines=%d -> %s\n",
        on.bad, on.runs, on.past, on.across, on.live, on.homes[0], on.homes[1], said,
        ok ? "PASS" : "CHECK (see the lines above)");
    // Control: ace_multiview_live_read_fix=0 (15.xy 0): the launch layout's texel while live; share 1 still right.
    const int offLines0 = log_count_here("live read fix: in force: off (ace_multiview_live_read_fix=0");
    const Sum off = runs(false, false, false);
    const int offLines = log_count_here("live read fix: in force: off (ace_multiview_live_read_fix=0") - offLines0;
    const bool offFails =
        off.bad == off.liveRuns && off.wrong[0] > 0 && off.wrong[1] > 0 && off.wrong[2] > 0 && offLines > 0;
    say("d3d12 multiview gate screen reads live control: ace_multiview_live_read_fix=0, runs wrong=%d of %d (the "
        "%d live ones; share 1 right), wrong offset %d select %d plain %d, off lines=%d -> %s\n",
        off.bad, off.runs, off.liveRuns, off.wrong[0], off.wrong[1], off.wrong[2], offLines,
        offFails ? "FAIL as it must" : "CHECK");
    // A wrapping sampler, the offset past the region's top and left edges (ACE's refraction samples with wrap): held
    // from below as from above; the mip read at LOD 1.5 at the region's edge never reads outside it (the coarser
    // mip's texel). Control: the key at 0; and the pixels a wrap of the scaled UV (no lower clamp) would send outside.
    const Sum wrapOn = runs(true, true, true);
    const bool wrapOk = wrapOn.bad == 0 && wrapOn.live && wrapOn.lowerTold > 0 && on.mipWrong == 0 &&
                        wrapOn.mipWrong == 0 && on.mipEdge > 0 && wrapOn.mipEdge > 0;
    say("d3d12 multiview gate screen reads wrap and mips: wrap runs wrong=%d of %d, held from below %d (a wrap of the "
        "scaled UV would read outside the region there); the trilinear LOD 1.5 read not 1: clamp %d, wrap %d, at a "
        "mip-2 edge %d / %d -> %s\n",
        wrapOn.bad, wrapOn.runs, wrapOn.lowerTold, on.mipWrong, wrapOn.mipWrong, on.mipEdge, wrapOn.mipEdge,
        wrapOk ? "PASS" : "CHECK (see the lines above)");
    const Sum wrapOff = runs(false, false, true);
    const bool wrapOffFails = wrapOff.bad == wrapOff.liveRuns && wrapOff.wrong[0] > 0 && wrapOff.mipWrong > 0;
    say("d3d12 multiview gate screen reads wrap and mips control: ace_multiview_live_read_fix=0, wrap runs wrong=%d of "
        "%d (the %d live ones), wrong offset %d, mip %d -> %s\n",
        wrapOff.bad, wrapOff.runs, wrapOff.liveRuns, wrapOff.wrong[0], wrapOff.mipWrong,
        wrapOffFails ? "FAIL as it must" : "CHECK");
    check(wrapOk, "screen reads: a wrapping sampler held from below too; a fractional LOD held at the coarser mip");
    check(wrapOffFails, "screen reads: wrap and mips: the key at 0 reads outside the region");
    // The two keys apart, the screen mask rules on (the plain read at pos / size the mask rule's, the offset, select
    // and mip reads the screen-read rule's): each key off alone sends only its own reads wrong; both on, both off.
    {
        struct Keys {
            bool read, mask;
        };
        int wrongBy[4][4] = {}, live[4] = {}, bad[4] = {};
        const Keys keys[4] = {{true, true}, {false, true}, {true, false}, {false, false}};
        const int readOff0 = log_count_here("live read fix: in force: off (ace_multiview_live_read_fix=0"),
                  maskOff0 = log_count_here("live mask fix: in force: off (ace_multiview_live_mask_fix=0");
        for (int k = 0; k < 4; ++k)
            for (const bool home : {false, true})
                for (size_t ci = 0; ci < cases.size(); ci += 2) {
                    const One& c = cases[ci];
                    ReadCase rc;
                    rc.share = c.share, rc.focusTextures = home, rc.density = home ? 3.0 : 2.0;
                    rc.fix = keys[k].read, rc.maskFix = keys[k].mask, rc.masks = true;
                    rc.centre[0] = c.x, rc.centre[1] = c.y;
                    const ReadRun t = screen_read_run(r, errors, rc);
                    for (int q = 0; q < 3; ++q) wrongBy[k][q] += std::max(t.wrong[q], 0);
                    wrongBy[k][3] += std::max(t.mipWrong, 0);
                    live[k] += c.share < 1 ? 1 : 0;
                    bad[k] += t.eyesWrong != 0 || t.errors != 0 || !t.liveOn || !t.pixels ? 1 : 0;
                }
        const int readOff = log_count_here("live read fix: in force: off (ace_multiview_live_read_fix=0") - readOff0,
                  maskOff = log_count_here("live mask fix: in force: off (ace_multiview_live_mask_fix=0") - maskOff0;
        auto reads = [&](int k) { return wrongBy[k][0] + wrongBy[k][1] + wrongBy[k][3]; };
        const bool keysOk = bad[0] + bad[1] + bad[2] + bad[3] == 0 && reads(0) == 0 && wrongBy[0][2] == 0 &&
                            wrongBy[1][0] > 0 && wrongBy[1][1] > 0 && wrongBy[1][3] > 0 && wrongBy[1][2] == 0 &&
                            reads(2) == 0 && wrongBy[2][2] > 0 && wrongBy[3][0] > 0 && wrongBy[3][2] > 0 &&
                            readOff > 0 && maskOff > 0;
        say("d3d12 multiview gate live read and mask keys apart: wrong (offset, select, plain = the mask rule's, mip): "
            "both on %d %d %d %d; read fix off %d %d %d %d; mask fix off %d %d %d %d; both off %d %d %d %d; runs "
            "with eye or error faults %d; off lines read %d mask %d -> %s\n",
            wrongBy[0][0], wrongBy[0][1], wrongBy[0][2], wrongBy[0][3], wrongBy[1][0], wrongBy[1][1], wrongBy[1][2],
            wrongBy[1][3], wrongBy[2][0], wrongBy[2][1], wrongBy[2][2], wrongBy[2][3], wrongBy[3][0], wrongBy[3][1],
            wrongBy[3][2], wrongBy[3][3], bad[0] + bad[1] + bad[2] + bad[3], readOff, maskOff,
            keysOk ? "PASS" : "CHECK");
        say("d3d12 multiview gate live read and mask keys apart control: both keys off, offset %d plain %d wrong -> "
            "%s\n",
            wrongBy[3][0], wrongBy[3][2], wrongBy[3][0] > 0 && wrongBy[3][2] > 0 ? "FAIL as it must" : "CHECK");
        check(keysOk, "live keys: the read fix and the mask fix each switch only their own reads, live");
    }
    // A shader both rules fail on still gets its twin (as before them); the bias too dropped last; every rewrite
    // failing (the control) refuses it.
    {
        mv::live_eyes_for_tests(true);
        std::string err;
        const auto vs = dxil::compile_hlsl(kStereoQuadVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err),
                   ps = dxil::compile_hlsl(kMaterialPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        auto twin = [&](uint32_t faults) {
            mv::twin_rule_faults_for_tests(faults);
            const mv::TwinShaders t =
                mv::twin_shaders({vs.data(), vs.size()}, {ps.data(), ps.size()}, dxil::kRemapSpace,
                                 dxil::kRemapRegister, L"", false, false, false, true);
            mv::twin_rule_faults_for_tests(0);
            return t;
        };
        const mv::TwinShaders both = twin(3), all = twin(7), none = twin(8), clean = twin(0);
        const bool twinOk = both.why.empty() && !both.ps.empty() && !both.readsRefused.empty() &&
                            !both.tileRefused.empty() && both.biased && all.why.empty() && !all.ps.empty() &&
                            !all.biased && !all.readsRefused.empty() && clean.why.empty() && clean.readsLive == 4 &&
                            clean.readsRefused.empty() && clean.tileRefused.empty();
        say("d3d12 multiview gate twin rules dropped: both rules fail: made=%d (reads refused=%d, tiles refused=%d, "
            "biased=%d); both and the bias: made=%d (biased=%d); none fail: reads=%d -> %s\n",
            both.why.empty() ? 1 : 0, both.readsRefused.empty() ? 0 : 1, both.tileRefused.empty() ? 0 : 1,
            both.biased ? 1 : 0, all.why.empty() ? 1 : 0, all.biased ? 1 : 0, clean.readsLive,
            twinOk ? "PASS" : "CHECK");
        say("d3d12 multiview gate twin rules dropped control: every rewrite fails: made=%d (%s) -> %s\n",
            none.why.empty() ? 1 : 0, none.why.c_str(), none.why.empty() ? "CHECK" : "FAIL as it must");
        check(twinOk, "twin rules: a shader both rules fail on still gets its twin, the bias dropped last");
        check(!none.why.empty(), "twin rules: the control refuses when every rewrite fails");
        mv::live_eyes_for_tests(false);
    }
    check(ok, "screen reads: live, the focus views' reads by an index land in the packed eyes, held to the region");
    check(offFails, "screen reads: the key at 0 reads the launch layout while live and says so");
    if (!ok || !offFails) {
        say("     log: %s\n", log_last_here("live mask fix").c_str());
        say("     log: %s\n", log_last_here("live eyes:").c_str());
    }
}

}  // namespace mv12test
