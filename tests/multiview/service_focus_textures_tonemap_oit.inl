// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus textures through the tonemap pass (the flags room, refusals, live sizes) and the scene colour's OIT
// composite.
                    // The non-colour room M (R16G16_FLOAT, the atlas's size: a flags room), cleared before each pass.
                    D3D12_RESOURCE_DESC md = colour->GetDesc();
                    md.DepthOrArraySize = 1;
                    md.Format = DXGI_FORMAT_R16G16_FLOAT;
                    md.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                    ComPtr<ID3D12Resource> mTex;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&mTex));
                    ComPtr<ID3D12DescriptorHeap> mRtvHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC mhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&mhd, IID_PPV_ARGS(&mRtvHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE mRtv = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_RENDER_TARGET_VIEW_DESC mrv{};
                    mrv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    mrv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    r.device->CreateRenderTargetView(mTex.Get(), &mrv, mRtv);
                    // Its table: t0 the scene colour (copied from the CPU heap), t1 the veil, t2 M, t3 the exposure.
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 700), cpuAt(stage.Get(), 0),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 701));
                    D3D12_SHADER_RESOURCE_VIEW_DESC msv = sv2;
                    msv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    r.device->CreateShaderResourceView(mTex.Get(), &msv, cpuAt(big.Get(), 702));
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 703), cpuAt(stage.Get(), 2),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    constexpr float kMask = 0.375f;
                    // (`between`: recorded after the reads are made readable, before the draw: an upscaler's hand-back)
                    std::function<void()> between;
                    auto aceFinal = [&](ID3D12PipelineState* pso, bool table4) {  // (the scene drawn first: record)
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), pso);
                        ID3D12DescriptorHeap* hs[] = {big.Get()};
                        r.list->SetDescriptorHeaps(1, hs);
                        const float mc[4] = {kMask, 0, 0, 0};
                        r.list->ClearRenderTargetView(mRtv, mc, 0, nullptr);
                        D3D12_RESOURCE_BARRIER b4[4] = {};
                        b4[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b4[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b4[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b4[3].Transition = {mTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(4, b4);
                        if (between) between();
                        const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
                        r.list->ClearRenderTargetView(swRtv, grey, 0, nullptr);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(table4 ? aRoot.Get() : gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(table4 ? 700 : 100));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b4) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(4, b4);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    };
                    // An 8-bit image's bytes at a 256-aligned pitch.
                    auto bytesP = [&](ID3D12Resource* t, D3D12_RESOURCE_STATES state, UINT w, UINT h, UINT& pitch) {
                        pitch = (w * 4 + 255) & ~255u;
                        const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                        D3D12_RESOURCE_DESC rbd = bd;
                        rbd.Width = uint64_t(pitch) * h;
                        ComPtr<ID3D12Resource> back;
                        r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back));
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {t, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
                        r.list->ResourceBarrier(1, &b);
                        D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                        dst.PlacedFootprint.Footprint = {t->GetDesc().Format, w, h, 1, pitch};
                        D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                        const D3D12_BOX box{0, 0, 0, w, h, 1};
                        r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                        std::vector<uint8_t> out(size_t(pitch) * h);
                        uint8_t* q = nullptr;
                        back->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        std::memcpy(out.data(), q, out.size());
                        back->Unmap(0, nullptr);
                        return out;
                    };
                    // The pass computed at the focus texture's size: the scene colour's focus texture at the same
                    // pixel, M's clear value, the veil as our resample leaves it (each texel the veil at the eye UV its
                    // place in the focus texture shows) sampled bilinearly at the pixel's UV over the focus texture.
                    struct Want {
                        UINT w = 0, h = 0;
                        std::vector<float> rgb;
                    };
                    auto want_now = [&]() {
                        Want out;
                        mv::Geometry geo{};
                        mv::geometry_latest(geo);
                        ID3D12Resource* ct = mv::focus_texture_of(colour.Get());
                        out.w = 2 * geo.focusW, out.h = geo.focusH;  // (slice 1: its size only, no pixels)
                        if (!ct || !geo.companion) return out;
                        UINT cw = 0, ch = 0;
                        const std::vector<uint8_t> cb = read_sub0(r, ct, D3D12_RESOURCE_STATE_COMMON, 16, cw, ch);
                        if (cw != 2 * geo.focusW || ch != geo.focusH) return Want{};
                        auto oursAt = [&](int i, int j, int c) {
                            i = std::clamp(i, 0, int(vw) - 1);
                            j = std::clamp(j, 0, int(vh) - 1);
                            const double u = (i + 0.5) / vw * geo.focusW / geo.eyeW,
                                         v = (j + 0.5) / vh * geo.focusH / geo.eyeH;
                            double eu = 0, ev = 0;
                            mv::veil_eye_uv(geo, u, v, eu, ev);
                            return c == 0 ? ramp(eu * vw - 0.5, vw) : ramp(ev * vh - 0.5, vh);
                        };
                        out.w = cw, out.h = ch;
                        out.rgb.resize(size_t(cw) * ch * 3);
                        for (UINT y = 0; y < ch; ++y)
                            for (UINT x = 0; x < cw; ++x) {
                                float a;
                                std::memcpy(&a, &cb[(size_t(y) * cw + x) * 16], 4);
                                const double tx = (x + 0.5) / cw * vw - 0.5, ty = (y + 0.5) / ch * vh - 0.5;
                                const int i0 = int(std::floor(tx)), j0 = int(std::floor(ty));
                                const double fx = tx - i0, fy = ty - j0;
                                const double vx =
                                    (oursAt(i0, j0, 0) * (1 - fx) + oursAt(i0 + 1, j0, 0) * fx) * (1 - fy) +
                                    (oursAt(i0, j0 + 1, 0) * (1 - fx) + oursAt(i0 + 1, j0 + 1, 0) * fx) * fy;
                                float* o = &out.rgb[(size_t(y) * cw + x) * 3];
                                o[0] = a, o[1] = kMask, o[2] = float(vx);
                            }
                        return out;
                    };
                    // The focus image shown now against `w`: -1 none shown, -2 another size, else the wrong channels;
                    // `black`: every pixel 0.
                    auto image_wrong = [&](const Want& w, bool& black) {
                        black = false;
                        ID3D12Resource* img = nullptr;
                        D3D12_RESOURCE_STATES st{};
                        if (!mv::debug_image(img, st) || !img) return -1;
                        const UINT iw = UINT(img->GetDesc().Width), ih = img->GetDesc().Height;
                        UINT pitch = 0;
                        const std::vector<uint8_t> q = bytesP(img, st, iw, ih, pitch);
                        black = std::all_of(q.begin(), q.end(), [](uint8_t b) { return b == 0; });
                        if (iw != w.w || ih != w.h) return -2;
                        if (w.rgb.empty()) return 0;
                        int wrong = 0;
                        for (UINT y = 0; y < ih; ++y)
                            for (UINT x = 0; x < iw; ++x)
                                for (int c = 0; c < 3; ++c)
                                    wrong += close_to(q[y * pitch + x * 4 + c] / 255.0,
                                                      srgb(w.rgb[(size_t(y) * iw + x) * 3 + c]), 2.5 / 255)
                                                 ? 0
                                                 : 1;
                        return wrong;
                    };
                    auto frame = [&](double density, ID3D12PipelineState* pso, bool table4) {
                        record(true);
                        aceFinal(pso, table4);
                        const Want w = want_now();
                        mv::frame_from(g, density, 0);
                        return w;
                    };
                    const uint64_t acePasses0 = mv::final_passes();
                    const int finalLines0 = log_count_here("focus textures: the final pass's pipeline");
                    int wrongAt[2] = {-9, -9}, ctlWrong = -9;
                    UINT sizeAt[2] = {};
                    const double densities[2] = {3.0, 4.0};  // (96 and 128 a view: 1.5x and 2x the eye's 64)
                    for (int k = 0; k < 2; ++k) {
                        Want w;
                        for (int i = 0; i < 5; ++i) w = frame(densities[k], acePso.Get(), true);
                        bool black = false;
                        wrongAt[k] = !w.rgb.empty() ? image_wrong(w, black) : -3;
                        sizeAt[k] = w.w;
                        if (k == 0) {  // (control: the atlas's viewport over the focus texture)
                            mv::focus_textures_final_atlas_vp(true);
                            Want c;
                            for (int i = 0; i < 2; ++i) c = frame(densities[k], acePso.Get(), true);
                            ctlWrong = !c.rgb.empty() ? image_wrong(c, black) : -3;
                            mv::focus_textures_final_atlas_vp(false);
                        }
                    }
                    const int finalLines = log_count_here("focus textures: the final pass's pipeline") - finalLines0;
                    const int ftErr = errors("focus textures: the final pass");
                    const bool ftOk = wrongAt[0] == 0 && wrongAt[1] == 0 && sizeAt[0] == 192 && sizeAt[1] == 256 &&
                                      mv::final_passes() > acePasses0 && finalLines >= 1 && ftErr == 0;
                    std::printf(
                        "d3d12 multiview gate focus-textures final pass: 1.5x %u wide wrong=%d, 2x %u wide wrong=%d, "
                        "drawn again=%llu, its line=%d, errors=%d -> %s\n",
                        sizeAt[0], wrongAt[0], sizeAt[1], wrongAt[1],
                        static_cast<unsigned long long>(mv::final_passes() - acePasses0), finalLines, ftErr,
                        ftOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf("     log: %s\n", log_last_here("focus textures: the final pass's pipeline").c_str());
                    std::printf("     log: %s\n", log_last_here("focus textures: guard read pipeline").c_str());
                    {
                        size_t kn = 0, ka = 0;
                        uint64_t kb = 0;
                        mv::focus_textures_kept(kn, kb, ka);
                        std::printf("     kept: %zu pixel shader(s) not read yet, %llu bytes; %zu answer(s)\n", kn,
                                    static_cast<unsigned long long>(kb), ka);
                    }
                    std::printf(
                        "d3d12 multiview gate focus-textures final pass control: the atlas's viewport, wrong=%d -> "
                        "%s\n",
                        ctlWrong, ctlWrong > 0 ? "FAIL as it must" : "CHECK (it matched)");
                    check(ftOk && ctlWrong > 0,
                          "focus textures: the final pass drawn over the whole focus texture at 1.5x and 2x matches "
                          "the pass computed at that size (scene copy, a room's focus texture, the veil resampled)");
                    // A pixel shader reading SV_Position: refused, every focus view in slice 1 capped, one line.
                    const int refusedLines0 = log_count_here("focus textures: refused by pipeline"),
                              offLines0 = log_count_here("focus textures: off: a reader can't take them");
                    for (int i = 0; i < 3; ++i) frame(3.0, posPso.Get(), false);
                    uint32_t pw = 0, ph = 0;
                    mv::focus_textures_size(pw, ph);
                    mv::Geometry pg{};
                    mv::geometry_latest(pg);
                    const int refusedLines = log_count_here("focus textures: refused by pipeline") - refusedLines0,
                              offLines = log_count_here("focus textures: off: a reader can't take them") - offLines0;
                    const std::string refusedLast = log_last_here("focus textures: refused by pipeline");
                    const bool posOk = pw == 0 && pg.capped && !pg.companion && refusedLines == 1 && offLines == 1 &&
                                       refusedLast.find("SV_Position") != std::string::npos &&
                                       errors("focus textures: SV_Position refused") == 0;
                    std::printf(
                        "d3d12 multiview gate focus-textures SV_Position: set=%ux%u capped whole=%d (%ux%u) refusal "
                        "lines=%d off lines=%d -> %s\n",
                        pw, ph, pg.capped && !pg.companion, pg.focusW, pg.focusH, refusedLines, offLines,
                        posOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf("     log: %s\n", refusedLast.c_str());
                    check(posOk,
                          "focus textures: a final pass reading SV_Position refuses them: slice 1 capped, one "
                          "line");
                    // Live size changes both ways across "fits" (density 1: 32 a view), every frame checked: a focus
                    // image shown is never black, never of another size than the pass it shows, never unprocessed.
                    const double sweep[] = {1.0, 3.0, 3.0, 1.0, 1.0, 4.0, 4.0, 3.5, 3.5, 1.0, 4.0, 4.0, 4.0};
                    int shown = 0, blackN = 0, staleN = 0, wrongN = 0, compShown = 0, heldN = 0;
                    Want prev;
                    for (const double d : sweep) {
                        const Want w = frame(d, acePso.Get(), true);
                        bool black = false;
                        int res = image_wrong(w, black);
                        if (res != -1) {
                            ++shown;
                            blackN += black ? 1 : 0;
                            compShown += w.rgb.empty() ? 0 : 1;
                            if (res != 0 && prev.w) {  // (the last good image held: the one before, as it was)
                                bool b2 = false;
                                if (image_wrong(prev, b2) == 0) res = 0, ++heldN;
                            }
                            staleN += res == -2 ? 1 : 0;
                            wrongN += res > 0 ? 1 : 0;
                        }
                        prev = w;
                    }
                    const bool sweepOk = blackN == 0 && staleN == 0 && wrongN == 0 && compShown >= 3 &&
                                         errors("focus textures: live sizes") == 0;
                    std::printf(
                        "d3d12 multiview gate focus-textures live sizes: %zu frames, shown=%d (focus textures %d, "
                        "the last good one held %d), black=%d stale size=%d wrong=%d -> %s\n",
                        sizeof(sweep) / sizeof(sweep[0]), shown, compShown, heldN, blackN, staleN, wrongN,
                        sweepOk ? "PASS" : "CHECK (see the numbers)");
                    check(sweepOk, "focus textures: live size changes both ways: no frame black, stale or unprocessed");
                    // ---- The scene colour's composite as ACE's (oitComposite): three rooms loaded at the pixel
                    // (int(SV_Position.xy), mip 0), a discard on a flag bit, added into the scene colour. With a set at
                    // 1.5x and 2x: drawn over the focus texture, equal to the same sum computed from the focus textures;
                    // the scene copy taken after it (the final pass's image is the composited scene). Controls: x + 1,
                    // SV_Position scaled, refused; a final pass loading a texture we don't replace at the pixel, refused.
                    {
                        constexpr char kCompositePs[] = R"(
Texture2D<float4> Acc : register(t0);
Texture2D<float4> Rev : register(t1);
Texture2D<float4> Flg : register(t2);
float4 main(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy) DELTA;
    float4 a = Acc.Load(int3(p, 0));
    float r = Rev.Load(int3(p, 0)).y;
    if (asuint(Flg.Load(int3(p, 0)).x) & 1) discard;
    return float4(a.xyz * (1 - r), 0);
})";
                        auto compositePs = [&](const char* delta, const char* posExpr) {
                            std::string src = kCompositePs;
                            src.replace(src.find("DELTA"), 5, delta);
                            src.replace(src.find("pos.xy"), 6, posExpr);
                            return dxil::compile_hlsl(src, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                        };
                        auto makePso = [&](const std::vector<uint8_t>& ps, bool add) {
                            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = apd;
                            d.PS = {ps.data(), ps.size()};
                            d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
                            if (add) {
                                auto& b = d.BlendState.RenderTarget[0];
                                b.BlendEnable = TRUE;
                                b.SrcBlend = b.DestBlend = D3D12_BLEND_ONE;
                                b.BlendOp = D3D12_BLEND_OP_ADD;
                                b.SrcBlendAlpha = D3D12_BLEND_ZERO;
                                b.DestBlendAlpha = D3D12_BLEND_ONE;
                                b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                            }
                            ComPtr<ID3D12PipelineState> p;
                            r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
                            return p;
                        };
                        const ComPtr<ID3D12PipelineState> compPso = makePso(compositePs("", "pos.xy"), true),
                                                          plusOnePso =
                                                              makePso(compositePs("+ int2(1, 0)", "pos.xy"), true),
                                                          scaledPso = makePso(compositePs("", "pos.xy * 0.5"), true);
                        // Three rooms (the scene colour's format, stereo-drawn): accumulation, reveal, flags.
                        D3D12_RESOURCE_DESC od = colour->GetDesc();
                        od.DepthOrArraySize = 1;
                        ComPtr<ID3D12Resource> oit[3];
                        ComPtr<ID3D12DescriptorHeap> oitRtvHeap;
                        const D3D12_DESCRIPTOR_HEAP_DESC ohd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
                        r.device->CreateDescriptorHeap(&ohd, IID_PPV_ARGS(&oitRtvHeap));
                        const UINT rtvStep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                        D3D12_CPU_DESCRIPTOR_HANDLE oitRtv[3];
                        for (int i = 0; i < 3; ++i) {
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od,
                                                              D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                              IID_PPV_ARGS(&oit[i]));
                            oitRtv[i] = oitRtvHeap->GetCPUDescriptorHandleForHeapStart();
                            oitRtv[i].ptr += SIZE_T(i) * rtvStep;
                            r.device->CreateRenderTargetView(oit[i].Get(), nullptr, oitRtv[i]);
                            r.device->CreateShaderResourceView(oit[i].Get(), &sv2, cpuAt(big.Get(), 710 + UINT(i)));
                        }
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 713), cpuAt(stage.Get(), 2),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        // (outside the stereo squares: the flag's bit 0 set there, so those pixels are discarded)
                        uint32_t flagBits = 0x3f800001u;
                        float flagClear;
                        std::memcpy(&flagClear, &flagBits, 4);
                        const float oitClear[3][4] = {{0.25f, 0.5f, 0.125f, 1}, {0, 0.75f, 0, 0}, {flagClear, 0, 0, 0}};
                        // (the rooms, their render target views and the composite's table in use: the three above
                        // and slot 710 unless a view-form gate below sets others)
                        ComPtr<ID3D12Resource>* curRooms = oit;
                        D3D12_CPU_DESCRIPTOR_HANDLE* curRtv = oitRtv;
                        UINT curTable = 710;
                        auto stereoInto = [&](int i) {  // (the game's stereo pipeline into room i: drawn in slice 1)
                            r.allocator->Reset();
                            r.list->Reset(r.allocator.Get(), pso.Get());
                            r.list->OMSetRenderTargets(1, &curRtv[i], FALSE, &dsv);
                            r.list->ClearRenderTargetView(curRtv[i], oitClear[i], 0, nullptr);
                            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                            r.list->SetGraphicsRootSignature(root.Get());
                            const float shift[4] = {};
                            r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)},
                                                {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                            r.list->RSSetScissorRects(2, sc);
                            r.list->RSSetViewports(2, v);
                            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                            const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                            r.list->IASetVertexBuffers(0, 1, &vbv);
                            r.list->DrawInstanced(4, 2, 0, 0);
                            r.list->Close();
                            ID3D12CommandList* lists[] = {r.list.Get()};
                            r.queue->ExecuteCommandLists(1, lists);
                            r.wait();
                        };
                        auto composite = [&](ID3D12PipelineState* p) {
                            r.allocator->Reset();
                            r.list->Reset(r.allocator.Get(), p);
                            ID3D12DescriptorHeap* hs[] = {big.Get()};
                            r.list->SetDescriptorHeaps(1, hs);
                            D3D12_RESOURCE_BARRIER b4[4] = {};
                            for (int i = 0; i < 3; ++i)
                                b4[i].Transition = {curRooms[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            b4[3].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(4, b4);
                            r.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                            const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                            r.list->RSSetViewports(1, &whole);
                            r.list->RSSetScissorRects(1, &sc);
                            r.list->SetGraphicsRootSignature(aRoot.Get());
                            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(curTable));
                            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                            r.list->DrawInstanced(3, 1, 0, 0);
                            for (auto& x : b4) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                            r.list->ResourceBarrier(4, b4);
                            r.list->Close();
                            ID3D12CommandList* lists[] = {r.list.Get()};
                            r.queue->ExecuteCommandLists(1, lists);
                            r.wait();
                        };
                        auto floats_of = [&](ID3D12Resource* t, UINT& w, UINT& h) {
                            const std::vector<uint8_t> b = read_sub0(r, t, D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                            std::vector<float> f(b.size() / 4);
                            std::memcpy(f.data(), b.data(), b.size());
                            return f;
                        };
                        // One frame: the scene, the OIT rooms, the composite, the final pass. `compWrong`: the scene
                        // colour's focus texture after the composite against before + the composite computed from
                        // the OIT rooms' focus textures (-1: no set).
                        auto oitFrame = [&](double density, ID3D12PipelineState* p, int& compWrong, UINT& compW) {
                            record(true);
                            for (int i = 0; i < 3; ++i) stereoInto(i);
                            compWrong = -1;
                            compW = 0;
                            ID3D12Resource* ct = mv::focus_texture_of(colour.Get());
                            ID3D12Resource* ot[3] = {mv::focus_texture_of(curRooms[0].Get()),
                                                     mv::focus_texture_of(curRooms[1].Get()),
                                                     mv::focus_texture_of(curRooms[2].Get())};
                            UINT w = 0, h = 0;
                            std::vector<float> before, src[3];
                            if (ct && ot[0] && ot[1] && ot[2]) {
                                before = floats_of(ct, w, h);
                                for (int i = 0; i < 3; ++i) {
                                    UINT w2 = 0, h2 = 0;
                                    src[i] = floats_of(ot[i], w2, h2);
                                    if (w2 != w || h2 != h) src[i].clear();
                                }
                            }
                            composite(p);
                            if (!before.empty() && !src[0].empty() && !src[1].empty() && !src[2].empty()) {
                                UINT w3 = 0, h3 = 0;
                                const std::vector<float> after = floats_of(ct, w3, h3);
                                compWrong = 0;
                                compW = w;
                                for (UINT i = 0; i < w * h && w3 == w && h3 == h; ++i) {
                                    uint32_t bits;
                                    std::memcpy(&bits, &src[2][i * 4], 4);
                                    for (int c = 0; c < 3; ++c) {
                                        const float want = (bits & 1) ? before[i * 4 + c]
                                                                      : before[i * 4 + c] +
                                                                            src[0][i * 4 + c] * (1 - src[1][i * 4 + 1]);
                                        compWrong += close_to(after[i * 4 + c], want, 1e-4) ? 0 : 1;
                                    }
                                }
                            }
                            aceFinal(acePso.Get(), true);
                            const Want fw = want_now();
                            mv::frame_from(g, density, 0);
                            return fw;
                        };
                        int compWrongAt[2] = {-9, -9}, imgWrongAt[2] = {-9, -9};
                        UINT compWAt[2] = {};
                        const int compLines0 = log_count_here("focus textures: the composite's pipeline");
                        for (int k = 0; k < 2; ++k) {
                            Want fw;
                            for (int i = 0; i < 5; ++i)
                                fw = oitFrame(densities[k], compPso.Get(), compWrongAt[k], compWAt[k]);
                            bool black = false;
                            imgWrongAt[k] = !fw.rgb.empty() ? image_wrong(fw, black) : -3;
                        }
                        const int compLines = log_count_here("focus textures: the composite's pipeline") - compLines0;
                        const int oitErr = errors("focus textures: the composite");
                        const bool oitOk = compWrongAt[0] == 0 && compWrongAt[1] == 0 && compWAt[0] == 192 &&
                                           compWAt[1] == 256 && imgWrongAt[0] == 0 && imgWrongAt[1] == 0 &&
                                           compLines >= 1 && oitErr == 0;
                        std::printf(
                            "d3d12 multiview gate focus-textures composite: 1.5x %u wide wrong=%d image_wrong=%d, 2x "
                            "%u "
                            "wide wrong=%d image_wrong=%d, its line=%d, errors=%d -> %s\n",
                            compWAt[0], compWrongAt[0], imgWrongAt[0], compWAt[1], compWrongAt[1], imgWrongAt[1],
                            compLines, oitErr, oitOk ? "PASS" : "CHECK (see the numbers)");
                        std::printf("     log: %s\n",
                                    log_last_here("focus textures: the composite's pipeline").c_str());
                        std::printf("     log: %s\n", log_last_here("focus textures: guard read pipeline").c_str());
                        check(oitOk,
                              "focus textures: the composite loaded at the pixel drawn over the focus texture at 1.5x "
                              "and 2x matches the sum computed there; the scene copy taken after it");
                        // Controls: each refused (its line names it), the set let go until another size.
                        auto refusedBy = [&](ID3D12PipelineState* p, double density, bool isFinal, const char* needle) {
                            const int n0 = log_count_here("focus textures: refused by pipeline");
                            int cw = 0;
                            UINT cwW = 0;
                            for (int i = 0; i < 3; ++i) {
                                if (isFinal) {
                                    record(true);
                                    aceFinal(p, true);
                                    mv::frame_from(g, density, 0);
                                } else {
                                    oitFrame(density, p, cw, cwW);
                                }
                            }
                            uint32_t sw2 = 0, sh2 = 0;
                            mv::focus_textures_size(sw2, sh2);
                            const std::string last = log_last_here("focus textures: refused by pipeline");
                            char ptr[32];
                            std::snprintf(ptr, sizeof(ptr), "%p", static_cast<void*>(p));
                            std::printf("     control %s: refusal lines=%d set=%ux%u log: %s\n", needle,
                                        log_count_here("focus textures: refused by pipeline") - n0, sw2, sh2,
                                        last.c_str());
                            return log_count_here("focus textures: refused by pipeline") - n0 == 1 && sw2 == 0 &&
                                   last.find(ptr) != std::string::npos && last.find(needle) != std::string::npos;
                        };
                        const bool plusOneRefused = refusedBy(plusOnePso.Get(), 3.5, false, "SV_Position");
                        const bool scaledRefused = refusedBy(scaledPso.Get(), 3.0, false, "SV_Position");
                        // A final pass loading a texture we don't replace (atlas-size, not a room) at the pixel.
                        constexpr char kOtherPs[] = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> V : register(t1);
Texture2D<float4> M : register(t2);
Texture2D<float4> N : register(t3);
SamplerState lin : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return float4(A.SampleLevel(lin, uv, 0).x, M.SampleLevel(lin, uv, 0).x, V.SampleLevel(lin, uv, 0).x,
                  N.Load(int3(pos.xy, 0)).x);
})";
                        const auto ops = dxil::compile_hlsl(kOtherPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                        D3D12_GRAPHICS_PIPELINE_STATE_DESC od2 = apd;
                        od2.PS = {ops.data(), ops.size()};
                        ComPtr<ID3D12PipelineState> otherPso;
                        r.device->CreateGraphicsPipelineState(&od2, IID_PPV_ARGS(&otherPso));
                        D3D12_RESOURCE_DESC nd = colour->GetDesc();  // (atlas-size, no render target: not a room)
                        nd.DepthOrArraySize = 1;
                        nd.Flags = D3D12_RESOURCE_FLAG_NONE;
                        ComPtr<ID3D12Resource> nTex;
                        {
                            const mv::OwnScope own;  // (made where the core doesn't see it: never a room)
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &nd,
                                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                              IID_PPV_ARGS(&nTex));
                        }
                        r.device->CreateShaderResourceView(nTex.Get(), &sv2, cpuAt(big.Get(), 703));
                        const bool otherRefused = refusedBy(otherPso.Get(), 3.5, true, "we don't replace");
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 703), cpuAt(stage.Get(), 2),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        std::printf(
                            "d3d12 multiview gate focus-textures composite controls: x + 1 refused=%d, SV_Position "
                            "scaled refused=%d, a texture we don't replace loaded at the pixel refused=%d -> %s\n",
                            plusOneRefused, scaledRefused, otherRefused,
                            plusOneRefused && scaledRefused && otherRefused ? "FAIL as they must (refused)"
                                                                            : "CHECK (one was taken)");
                        check(plusOneRefused && scaledRefused && otherRefused &&
                                  errors("focus textures: composite controls") == 0,
                              "focus textures: a load beside the pixel, a scaled SV_Position and a same-pixel load of "
                              "a texture we don't replace each refuse the set");
                        mv::frame_from(g, 1.0, 0);
