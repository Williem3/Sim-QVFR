// (part of dxil_rewrite_sky_test.cpp) The sky eye fix on WARP: the twin of a stereo sky (mv::twin_shaders, the doubled
// kind: instance doubling, four viewports) draws a map that holds, at each texel, the grid's own ray there (a
// direction-coded map); rows 10-13 are each eye's remap as the core makes it (logic_sky_eye.h). Every pixel of both
// eyes and both focus views (an off-centre gaze) must read its own direction within half a map texel wherever the
// grid holds it; a grid that fits both eyes must draw bit for bit as the rows' "off"; the rows off (the key at 0) read
// the eye's own UV: the right eye off by many texels (the control).

constexpr double kPi = 3.14159265358979323846;
double rad(double d) {
    return d * kPi / 180.0;
}
struct Eye {
    double left, right, up, down, yaw = 0;
};
Eye fov(double l, double r, double u, double d, double yaw = 0) {
    return {-std::tan(rad(l)), std::tan(rad(r)), std::tan(rad(u)), -std::tan(rad(d)), yaw};
}
mv::SkyEyeProjection projection(const Eye& e) {
    mv::SkyEyeProjection p;
    const double c = std::cos(rad(e.yaw)), s = std::sin(rad(e.yaw));
    const double rows[3][3] = {{c, 0, -s}, {0, 1, 0}, {s, 0, c}};
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) p.view[r][k] = rows[r][k];
    const double w = e.right - e.left, h = e.up - e.down;
    p.proj[0][0] = 2 / w, p.proj[0][2] = -(e.right + e.left) / w;
    p.proj[1][1] = 2 / h, p.proj[1][2] = -(e.up + e.down) / h;
    p.proj[2][2] = 1;
    return p;
}
std::array<double, 3> direction(const mv::SkyEyeProjection& p, double ndcX, double ndcY) {
    mv::SkyMat3 inv;
    mv::sky_inverse(mv::sky_eye_matrix(p), inv);
    return mv::sky_apply3(inv, ndcX, ndcY, 1);
}
mv::SkyGrid grid_for(const Eye& e, uint32_t w, uint32_t h) {
    const mv::SkyEyeProjection p = projection(e);
    auto at = [&](double s, double t) { return direction(p, 2 * (s + 0.5) / w - 1, 1 - 2 * (t + 0.5) / h); };
    mv::SkyGrid g;
    g.w = w, g.h = h;
    const auto o = at(0, 0), x = at(1, 0), y = at(0, 1);
    for (int c = 0; c < 3; ++c) g.origin[c] = o[c], g.dx[c] = x[c] - o[c], g.dy[c] = y[c] - o[c];
    return g;
}

constexpr UINT kView = 48, kViews = 4, kTargetW = kView * kViews, kMapW = 40, kMapH = 32, kCells = 48;
constexpr float kBox = 0.4f, kCentre[2][2] = {{-0.3f, 0.1f}, {0.3f, 0.1f}};  // (the focus boxes in each eye's NDC)

struct SkyDraw {
    std::vector<float> px;  // kTargetW x kView RGBA
    bool ok = false;
};
// One draw of the twin: the eyes' projections in the game's Pass rows, the map from `grid`, rows 10-13 `h`.
SkyDraw sky_draw(Gpu& g, const mv::TwinShaders& t, const mv::SkyEyeProjection (&eyes)[2], const mv::SkyGrid& grid,
                 const float (&h)[2][8]) {
    SkyDraw out;
    const D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {1, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {1, &srv};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[2].Descriptor = {dxil::kRemapRegister, dxil::kRemapSpace};
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderRegister = 1;
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob, err;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
        return out;
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get();
    d.VS = {t.vs.data(), t.vs.size()};
    d.PS = {t.ps.data(), t.ps.size()};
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
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
        std::printf("     sky warp: the twin's pipeline refused\n");
        return out;
    }
    // Buffers: the Pass rows, our rows, the sky's vertices (a tessellated plane of directions z = 1), the map's texels.
    std::vector<float> pass(128 * 4, 0.0f), ours(dxil::kMaskRows * 4, 0.0f), verts;
    auto eye_rows = [&](const mv::SkyEyeProjection& e, int viewRow, int projRow) {
        for (int k = 0; k < 4; ++k)
            for (int c = 0; c < 3; ++c) pass[(viewRow + k) * 4 + c] = static_cast<float>(e.view[k][c]);
        const int at[3] = {projRow, projRow + 1, projRow + 3};
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 4; ++k) pass[at[r] * 4 + k] = static_cast<float>(e.proj[r][k]);
    };
    eye_rows(eyes[0], 5, 13);
    eye_rows(eyes[1], 106, 110);
    for (int e = 0; e < 2; ++e) {  // (rows 0, 1: each eye's focus clip remap; the box around its centre)
        ours[e * 4 + 0] = ours[e * 4 + 1] = 1 / kBox;
        ours[e * 4 + 2] = -kCentre[e][0] / kBox, ours[e * 4 + 3] = -kCentre[e][1] / kBox;
        std::memcpy(&ours[(dxil::kSkyRow + 2 * e) * 4], h[e], sizeof(h[e]));
    }
    for (UINT j = 0; j < kCells; ++j)
        for (UINT i = 0; i < kCells; ++i) {
            const float x0 = -4 + 8.0f * i / kCells, x1 = -4 + 8.0f * (i + 1) / kCells, y0 = -4 + 8.0f * j / kCells,
                        y1 = -4 + 8.0f * (j + 1) / kCells;
            const float q[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
            for (const auto& v : q) verts.insert(verts.end(), {v[0], v[1], 1.0f});
        }
    std::vector<float> texels(kMapW * kMapH * 4);
    for (UINT j = 0; j < kMapH; ++j)
        for (UINT i = 0; i < kMapW; ++i) {
            double r[3], n = 0;
            for (int c = 0; c < 3; ++c) r[c] = grid.origin[c] + i * grid.dx[c] + j * grid.dy[c], n += r[c] * r[c];
            for (int c = 0; c < 3; ++c) texels[(j * kMapW + i) * 4 + c] = static_cast<float>(r[c] / std::sqrt(n));
            texels[(j * kMapW + i) * 4 + 3] = 1;
        }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rbp{D3D12_HEAP_TYPE_READBACK};
    const UINT64 passAt = 0, oursAt = 4096, vertAt = 8192, texAt = vertAt + ((verts.size() * 4 + 4095) & ~4095ull);
    const UINT texPitch = (kMapW * 16 + 255) & ~255u;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           texAt + UINT64(texPitch) * kMapH,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> buf, map, target, readback;
    g.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&buf));
    uint8_t* m = nullptr;
    buf->Map(0, nullptr, reinterpret_cast<void**>(&m));
    std::memcpy(m + passAt, pass.data(), pass.size() * 4);
    std::memcpy(m + oursAt, ours.data(), ours.size() * 4);
    std::memcpy(m + vertAt, verts.data(), verts.size() * 4);
    for (UINT j = 0; j < kMapH; ++j) std::memcpy(m + texAt + j * texPitch, &texels[j * kMapW * 4], kMapW * 16);
    buf->Unmap(0, nullptr);
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kMapW,
                           kMapH,
                           1,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    g.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&map));
    td.Width = kTargetW, td.Height = kView, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    g.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&target));
    const UINT rowPitch = (kTargetW * 16 + 255) & ~255u;
    bd.Width = UINT64(rowPitch) * kView;
    g.device->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&readback));
    ComPtr<ID3D12DescriptorHeap> srvHeap, rtvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap));
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    g.device->CreateShaderResourceView(map.Get(), nullptr, srvHeap->GetCPUDescriptorHandleForHeapStart());
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    g.allocator->Reset();
    g.list->Reset(g.allocator.Get(), pso.Get());
    {
        D3D12_TEXTURE_COPY_LOCATION dst{map.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{buf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = {texAt, {DXGI_FORMAT_R32G32B32A32_FLOAT, kMapW, kMapH, 1, texPitch}};
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {map.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        g.list->ResourceBarrier(1, &b);
    }
    const float clear[4] = {-9, -9, -9, -9};
    g.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    ID3D12DescriptorHeap* hs[] = {srvHeap.Get()};
    g.list->SetDescriptorHeaps(1, hs);
    g.list->SetGraphicsRootSignature(root.Get());
    g.list->SetGraphicsRootConstantBufferView(0, buf->GetGPUVirtualAddress() + passAt);
    g.list->SetGraphicsRootDescriptorTable(1, srvHeap->GetGPUDescriptorHandleForHeapStart());
    g.list->SetGraphicsRootConstantBufferView(2, buf->GetGPUVirtualAddress() + oursAt);
    D3D12_VIEWPORT vps[kViews];
    D3D12_RECT scs[kViews];
    for (UINT v = 0; v < kViews; ++v) {
        vps[v] = {float(v * kView), 0, float(kView), float(kView), 0, 1};
        scs[v] = {LONG(v * kView), 0, LONG((v + 1) * kView), LONG(kView)};
    }
    g.list->RSSetViewports(kViews, vps);
    g.list->RSSetScissorRects(kViews, scs);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VERTEX_BUFFER_VIEW vbv{buf->GetGPUVirtualAddress() + vertAt, UINT(verts.size() * 4), 12};
    g.list->IASetVertexBuffers(0, 1, &vbv);
    g.list->DrawInstanced(UINT(verts.size() / 3), 4, 0, 0);  // (the game's 2 instances doubled: focus in bit 0)
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.PlacedFootprint = {0, {DXGI_FORMAT_R32G32B32A32_FLOAT, kTargetW, kView, 1, rowPitch}};
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    g.run();
    out.px.resize(size_t(kTargetW) * kView * 4);
    readback->Map(0, nullptr, reinterpret_cast<void**>(&m));
    for (UINT y = 0; y < kView; ++y) std::memcpy(&out.px[size_t(y) * kTargetW * 4], m + y * rowPitch, kTargetW * 16);
    readback->Unmap(0, nullptr);
    out.ok = true;
    return out;
}

// Per view: the worst error (map texels) between the texel the read direction is at and the one holding the pixel's
// own direction, over the pixels whose direction the grid holds (a texel inside its first and last centres).
struct ViewErrors {
    double worst[kViews] = {};
    int pixels[kViews] = {}, uncovered = 0;
};
ViewErrors view_errors(const SkyDraw& d, const mv::SkyEyeProjection (&eyes)[2], const mv::SkyGrid& grid) {
    ViewErrors out;
    mv::SkyMat3 gi;
    mv::sky_inverse(mv::sky_grid_matrix(grid), gi);
    for (UINT v = 0; v < kViews; ++v)
        for (UINT y = 0; y < kView; ++y)
            for (UINT x = 0; x < kView; ++x) {
                const float* p = &d.px[(size_t(y) * kTargetW + v * kView + x) * 4];
                if (p[3] != 1.0f) {
                    ++out.uncovered;
                    continue;
                }
                const int e = v & 1;
                double nx = (x + 0.5) / kView * 2 - 1, ny = 1 - (y + 0.5) / kView * 2;
                if (v >= 2) nx = kCentre[e][0] + kBox * nx, ny = kCentre[e][1] + kBox * ny;
                const auto want = mv::sky_apply3(gi, direction(eyes[e], nx, ny)[0], direction(eyes[e], nx, ny)[1],
                                                 direction(eyes[e], nx, ny)[2]);
                const auto got = mv::sky_apply3(gi, p[0], p[1], p[2]);
                if (!(want[2] > 0) || !(got[2] > 0)) continue;
                const double ws = want[0] / want[2], wt = want[1] / want[2];
                if (ws < 0.5 || wt < 0.5 || ws > grid.w - 1.5 || wt > grid.h - 1.5) continue;  // (held at the edge)
                const double err = std::max(std::fabs(got[0] / got[2] - ws), std::fabs(got[1] / got[2] - wt));
                out.worst[v] = std::max(out.worst[v], err);
                ++out.pixels[v];
            }
    return out;
}

void sky_warp_checks() {
    Gpu g;
    if (!g.make()) {
        std::puts("note no WARP device: the sky draw checks skipped");
        return;
    }
    const auto vs = dxil::compile_hlsl(sky_vs(true, "0.5 - cy / cw * 0.5"), {L"-T", L"vs_6_0", L"-E", L"main"});
    const auto ps = dxil::compile_hlsl(kSkyPs1, {L"-T", L"ps_6_0", L"-E", L"main"});
    // (through the twin cache, as a game's second launch: rewritten once, then read with its sidecar)
    const std::wstring cache = temp_path(L"mv12-sky-cache");
    std::error_code gone;
    std::filesystem::remove_all(cache, gone);
    const D3D12_SHADER_BYTECODE vb{vs.data(), vs.size()}, pb{ps.data(), ps.size()};
    const mv::TwinShaders made = mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache);
    const mv::TwinShaders t = mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache);
    std::printf(
        "dxil sky gate warp twin cache: rewritten %d then from the cache %d, the same bytes %d, sky samples %d "
        "%d -> %s\n",
        !made.fromCache, t.fromCache, made.ps == t.ps && made.vs == t.vs, made.skySamples, t.skySamples,
        !made.fromCache && t.fromCache && made.ps == t.ps && t.skySamples == 1 ? "PASS" : "CHECK");
    check(!made.fromCache && t.fromCache && made.ps == t.ps && t.skySamples == 1,
          "sky warp: the twin read back from the cache with its sky samples");
    std::printf("dxil sky gate warp twin: %s, sky samples %d%s%s -> %s\n", t.why.empty() ? "made" : t.why.c_str(),
                t.skySamples, t.skyWhy.empty() ? "" : ": ", t.skyWhy.c_str(),
                t.why.empty() && t.skySamples == 1 ? "PASS" : "CHECK");
    check(t.why.empty() && t.skySamples == 1, "sky warp: the twin remaps the sky's sample at the eye's UV");
    if (!t.why.empty()) return;
    const Eye left = fov(55.08, 45.54, 44.55, 44.55), right = fov(45.54, 55.08, 44.55, 44.55);
    const Eye sym = fov(50.31, 50.31, 44.55, 44.55), centre = fov(55.08, 55.08, 44.55, 44.55);
    const Eye cantL = fov(55.08, 45.54, 44.55, 44.55, -5), cantR = fov(45.54, 55.08, 44.55, 44.55, 5);
    struct Case {
        const char* name;
        Eye eye[2];
        Eye grid;
        uint32_t gridW;
    };
    const Case cases[] = {{"uneven, the left eye's grid", {left, right}, left, kMapW},
                          {"a centred grid", {left, right}, centre, kMapW},
                          {"canted eyes", {cantL, cantR}, cantL, kMapW},
                          {"symmetric eyes", {sym, sym}, sym, kMapW}};
    const float off[2][8] = {};
    for (const Case& c : cases) {
        const mv::SkyEyeProjection eyes[2] = {projection(c.eye[0]), projection(c.eye[1])};
        mv::SkyGrid grid = grid_for(c.grid, c.gridW, kMapH);
        float h[2][8];
        bool identity[2];
        for (int e = 0; e < 2; ++e) {  // (as frame() writes them: the identity as the game's read)
            const mv::SkyRemap r = mv::sky_remap(grid, eyes[e]);
            identity[e] = r.ok && r.identity;
            for (int k = 0; k < 8; ++k) h[e][k] = r.ok && !r.identity ? r.h[k] : 0.0f;
        }
        const SkyDraw on = sky_draw(g, t, eyes, grid, h), gameRead = sky_draw(g, t, eyes, grid, off);
        if (!on.ok || !gameRead.ok) {
            check(false, "sky warp: drawn");
            continue;
        }
        const ViewErrors a = view_errors(on, eyes, grid), b = view_errors(gameRead, eyes, grid);
        bool ok = a.uncovered == 0;
        for (UINT v = 0; v < kViews; ++v) ok = ok && a.pixels[v] > 0 && a.worst[v] < 0.5;
        bool same = std::memcmp(on.px.data(), gameRead.px.data(), on.px.size() * 4) == 0;
        if (identity[0] && identity[1]) {  // (and the remap's own path at the identity: bit for bit as the game's read)
            const float one[2][8] = {{1, 0, 0, 0, 1, 0, 0, 0}, {1, 0, 0, 0, 1, 0, 0, 0}};
            const SkyDraw through = sky_draw(g, t, eyes, grid, one);
            same = same && through.ok && std::memcmp(through.px.data(), gameRead.px.data(), through.px.size() * 4) == 0;
            ok = ok && same;
        }
        std::printf(
            "dxil sky gate warp %s: worst texels left %.3f right %.3f left focus %.3f right focus %.3f (pixels %d %d "
            "%d %d, uncovered %d); the game's read right %.2f right focus %.2f; identity %d %d, bit for bit as the "
            "game's read %d -> %s\n",
            c.name, a.worst[0], a.worst[1], a.worst[2], a.worst[3], a.pixels[0], a.pixels[1], a.pixels[2], a.pixels[3],
            a.uncovered, b.worst[1], b.worst[3], identity[0], identity[1], same, ok ? "PASS" : "CHECK");
        check(ok, c.name);
        // (an eye given the game's read draws byte for byte as the game's read: its view and its focus view)
        for (int e = 0; e < 2; ++e) {
            if (!identity[e]) continue;
            bool eyeSame = true;
            for (UINT v = static_cast<UINT>(e); v < kViews; v += 2)
                for (UINT y = 0; y < kView; ++y)
                    eyeSame =
                        eyeSame && std::memcmp(&on.px[(size_t(y) * kTargetW + v * kView) * 4],
                                               &gameRead.px[(size_t(y) * kTargetW + v * kView) * 4], kView * 16) == 0;
            std::printf("dxil sky gate warp %s: the %s eye's views byte for byte as the game's read %d -> %s\n", c.name,
                        e ? "right" : "left", eyeSame, eyeSame ? "PASS" : "CHECK");
            check(eyeSame, "sky warp: an eye with the game's read is unchanged");
        }
        if (std::strcmp(c.name, "uneven, the left eye's grid") == 0) {
            const bool fails = b.worst[1] > 0.5 && b.worst[3] > 0.5 && b.worst[0] < 0.5;
            std::printf(
                "dxil sky gate warp control: the rows off (ace_multiview_sky_eye_fix=0): right %.2f right "
                "focus %.2f left %.3f texels -> %s\n",
                b.worst[1], b.worst[3], b.worst[0], fails ? "FAIL as it must" : "CHECK");
            check(fails, "sky warp control: the game's read of the right eye misses its direction");
        }
    }
}

// The cache with the key off: no sky sidecar written or needed, a hit on the second read, the twin's bytes as without
// the fix; with it on, a key of its own (rewritten once) and its sidecar.
void sky_cache_checks() {
    const auto vs = dxil::compile_hlsl(sky_vs(true, "0.5 - cy / cw * 0.5"), {L"-T", L"vs_6_0", L"-E", L"main"});
    const auto ps = dxil::compile_hlsl(kSkyPs1, {L"-T", L"ps_6_0", L"-E", L"main"});
    const D3D12_SHADER_BYTECODE vb{vs.data(), vs.size()}, pb{ps.data(), ps.size()};
    const std::wstring cache = temp_path(L"mv12-sky-cache-off");
    std::error_code gone;
    std::filesystem::remove_all(cache, gone);
    auto sky_files = [&] {
        int n = 0;
        for (const auto& e : std::filesystem::directory_iterator(cache, gone))
            n += e.path().wstring().find(L".sky.txt") != std::wstring::npos ? 1 : 0;
        return n;
    };
    mv::sky_eye_fix_launch_for_tests(0);
    const mv::TwinShaders a = mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache);
    const mv::TwinShaders b = mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache);
    const int offFiles = sky_files();
    const bool off = !a.fromCache && b.fromCache && a.ps == b.ps && a.skySamples == 0 && offFiles == 0;
    mv::sky_eye_fix_launch_for_tests(1);
    const mv::TwinShaders c = mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache);
    const mv::TwinShaders d = mv::twin_shaders(vb, pb, dxil::kRemapSpace, dxil::kRemapRegister, cache);
    const bool on =
        !c.fromCache && d.fromCache && c.skySamples == 1 && d.skySamples == 1 && sky_files() == 1 && c.ps != a.ps;
    std::printf("dxil sky gate cache key off: rewritten %d then hit %d, sky files %d, samples %d -> %s\n", !a.fromCache,
                b.fromCache, offFiles, a.skySamples, off ? "PASS" : "CHECK");
    std::printf(
        "dxil sky gate cache key off control: the key on, rewritten %d (another key) then hit %d, sky files "
        "%d -> %s\n",
        !c.fromCache, d.fromCache, sky_files(), on ? "FAIL as it must" : "CHECK");
    check(off && on, "sky cache: the key off reads and writes no sidecar, its twins as before; on, its own key");
    std::filesystem::remove_all(cache, gone);
}
