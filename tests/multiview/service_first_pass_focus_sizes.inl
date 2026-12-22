// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. The first stereo pass through the real hooks (slice 0 holds the eyes, slice 1 the focus views) and the focus
// texture sizes that fit the eye or not.
    {  // Launch 4's room (2076x833 x2, one sample): its slice-1 views and the probe's footprint on the device
        D3D12_RESOURCE_DESC xd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                               0,
                               2076,
                               833,
                               2,
                               1,
                               DXGI_FORMAT_R16G16B16A16_FLOAT,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> xt;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &xd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&xt));
        ComPtr<ID3D12DescriptorHeap> xh;
        D3D12_DESCRIPTOR_HEAP_DESC xhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
        r.device->CreateDescriptorHeap(&xhd, IID_PPV_ARGS(&xh));
        errors("before the room views");
        // ACE's own view (a Texture2DMS one: its MSAA shaders with MSAA off) as slice 1's: valid, kept as it is.
        D3D12_SHADER_RESOURCE_VIEW_DESC xv{};
        xv.Format = xd.Format;
        xv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        xv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        const bool msSliced = mv::slice_srv(xv) && !mv::srv_fault(&xd, &xv, false);
        r.device->CreateShaderResourceView(xt.Get(), &xv, xh->GetCPUDescriptorHandleForHeapStart());
        const int msErrors = errors("ACE's Texture2DMS view of a single-sample room as slice 1's");
        // A stale record (an MSAA texture of 8 mips at the same address before): made from the live desc.
        D3D12_SHADER_RESOURCE_VIEW_DESC stale{};
        stale.Format = xd.Format;
        stale.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        stale.Texture2D.MostDetailedMip = 3;
        stale.Texture2D.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC fit{};
        const bool made = !mv::view_record_current(2076, 833, xd.Format, 8, 4, xd) &&
                          mv::room_slice_srv_from_live(xd, false, &stale, false, fit) &&
                          fit.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                          fit.Texture2DArray.FirstArraySlice == 1 && fit.Texture2DArray.MipLevels == 1 &&
                          !mv::srv_fault(&xd, &fit, false);
        r.device->CreateShaderResourceView(xt.Get(), &fit, xh->GetCPUDescriptorHandleForHeapStart());
        const int fitErrors = errors("a stale record's slice-1 view made from the live desc");
        // The probe's footprint of launch 4's box (2076x724 of fmt 31) as the device sizes it.
        D3D12_RESOURCE_DESC pd2{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                2076,
                                724,
                                1,
                                1,
                                DXGI_FORMAT_R8G8B8A8_SNORM,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT pfp{};
        UINT64 ptotal = 0;
        r.device->GetCopyableFootprints(&pd2, 0, 1, 0, &pfp, nullptr, nullptr, &ptotal);
        const bool sized = ptotal == mv::footprint_bytes(pfp.Footprint) && ptotal == 6116208;
        const bool ok = msSliced && !msErrors && made && !fitErrors && sized;
        std::printf(
            "d3d12 multiview gate F1b room views: ace_ms_view=%d ms_errors=%d stale_fit=%d fit_errors=%d "
            "probe_total=%llu footprint=%llu -> %s\n",
            msSliced, msErrors, made, fitErrors, static_cast<unsigned long long>(ptotal),
            static_cast<unsigned long long>(mv::footprint_bytes(pfp.Footprint)),
            ok ? "PASS" : "CHECK (see the FAIL lines)");
        check(ok, "service: launch 4's room views and probe footprint valid on the device (debug layer)");
    }

    auto record = [&](bool stereo, bool subresourceBarriers = false, int draws = 1) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());  // (the game's own pipeline; the twin chosen at the draw)
        const float clear[4] = {-1, -1, -1, -1};
        if (subresourceBarriers) {  // a game moving only subresource 0 (the one it knows): slice 1 must follow
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(1, &b);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
        }
        r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        r.list->SetGraphicsRootSignature(root.Get());
        const float shift[4] = {};
        r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
        D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                               {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        D3D12_RECT s[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        if (stereo) {
            r.list->RSSetScissorRects(2, s);
            r.list->RSSetViewports(2, v);
        } else {
            r.list->RSSetScissorRects(1, s);
            r.list->RSSetViewports(1, v);
        }
        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
        r.list->IASetVertexBuffers(0, 1, &vbv);
        for (int i = 0; i < draws; ++i) r.list->DrawInstanced(4, 2, 0, 0);
        // As a game leaves its scene colour after the pass (the debug compose copies slice 1 here), and back.
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto wrong_eyes = [&]() {
        const std::vector<float> eyes = read_slice(r, colour.Get(), 0);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &eyes[(y * kAtlasW + x) * 4];
                const UINT lx = x % kEye;
                const bool in = lx >= kEye / 4 && lx < kEye / 2 && y >= kEye / 2 && y < kEye * 3 / 4;
                wrong += (in ? close_to(c[0], x + 0.5, 1e-3) && close_to(c[1], y + 0.5, 1e-3) : c[0] == -1.0f) ? 0 : 1;
            }
        return wrong;
    };
    char what[200];

    // Before any frame's geometry: the twin is bound with our constants as they start (zero: flag 0), no focus pass,
    // the eyes as the game draws them, nothing the debug layer objects to.
    record(true);
    const int wrongBefore = wrong_eyes();
    std::snprintf(
        what, sizeof(what),
        "service: a frame recorded before any geometry: the game's own pipeline (twin binds %llu), no focus pass, eyes "
        "right (%d wrong), no debug layer error",
        static_cast<unsigned long long>(mv::count(mv::kTwinBinds)), wrongBefore);
    check(mv::count(mv::kTwinBinds) == 0 && mv::count(mv::kDoubledDraws) == 0 && wrongBefore == 0 &&
              errors("before geometry") == 0,
          what);

    mv::Geometry g;
    g.box = 0.5;
    g.centre[1][0] = 0.25f;
    g.centre[1][1] = -0.25f;
    mv::frame_from(g, 1.0, 0);  // focus 32x32 each
    mv::Geometry bad = g;
    bad.box = std::nan("");
    mv::frame_from(bad, 1.0, 0);  // ignored (logged): the last geometry stays
    record(true, true);
    mv::Geometry used = g;
    used.eyeW = used.eyeH = kEye;
    mv::focus_size(used, 1.0, 0);
    const int wrongEyes = wrong_eyes();
    {   // A stereo pass through the real hooks into a colour room and a depth room (its draws doubled): both booked as
        // holding the focus views (the composite's inputs), not only its first render target. Control: the debug
        // source's tallies (each pass's first render target only: the rule f1d30 had) don't have the depth room.
        bool colourDrawn = false, colourFirst = false, depthDrawn = false, depthFirst = false;
        mv::slice1_booked(colour.Get(), colourDrawn, colourFirst);
        mv::slice1_booked(depth.Get(), depthDrawn, depthFirst);
        const bool ok = colourDrawn && depthDrawn && mv::count(mv::kDoubledDraws) > 0;
        std::printf(
            "d3d12 multiview gate oit composite inputs hooks: a doubled stereo pass into colour + depth rooms, booked "
            "colour=%d depth=%d -> %s\n",
            colourDrawn ? 1 : 0, depthDrawn ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate oit composite inputs hooks control: the first render target only, colour=%d depth=%d "
            "-> %s\n",
            colourFirst ? 1 : 0, depthFirst ? 1 : 0, colourFirst && !depthFirst ? "FAIL as it must" : "CHECK");
        check(ok && colourFirst && !depthFirst,
              "post: every target of a pass with focus draws is booked through the real hooks (the depth too)");
    }
    const std::vector<float> focus = read_slice(r, colour.Get(), 1);
    const int wrongFocus = wrong_focus_pixels(focus, used);
    std::snprintf(
        what, sizeof(what),
        "service: subresource-0 barriers on the room texture mirrored to slice 1 (%llu), no debug layer error",
        static_cast<unsigned long long>(mv::count(mv::kBarriersMirrored)));
    check(mv::count(mv::kBarriersMirrored) >= 2 && errors("subresource barriers, focus pass") == 0, what);
    std::snprintf(what, sizeof(what), "service: slice 0 holds the eyes as drawn (%d wrong pixels)", wrongEyes);
    check(wrongEyes == 0, what);
    std::snprintf(
        what, sizeof(what),
        "service: slice 1 holds both focus views, remapped and mapped back (%d wrong pixels; draws made twice %llu)",
        wrongFocus, static_cast<unsigned long long>(mv::count(mv::kDoubledDraws)));
    check(wrongFocus == 0 && mv::count(mv::kDoubledDraws) == 1 && mv::count(mv::kSliceClears) >= 2, what);
    check(mv::count(mv::kTwinBinds) >= 1 && mv::count(mv::kTwinBinds) <= mv::count(mv::kDoubledDraws),
          "service: the twin bound for the doubled draw (left bound for the list's next doubled draw)");
    // Focus textures ([experiment] ace_multiview_focus_textures): the gates below, run later in the session; here too
    // (right after the first focus pass, before the coverage gate's own checks: those then see the gates' frames)
    // SIM_QVFR_FT_RUNS times when it is set (a loop for a fault seen once in a while).
    // (twins the focus group gates make, and their queue's hits and misses: the absolute counts checked later are without)
    uint64_t grpTwins = 0, grpHits = 0, grpMisses = 0;
    auto focus_textures_gates =
        [&]() {  // Focus textures ([experiment] ace_multiview_focus_textures): the asked size past the eye (64) drawn at its size
            // into a one-slice texture per room, every stereo draw split; a size that fits stays in slice 1.
            mv::set_focus_textures(true);
            mv::focus_textures_settle_ms(0);
            ComPtr<ID3D12CommandAllocator> a2;
            ComPtr<ID3D12GraphicsCommandList> l2;
            r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a2));
            r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2.Get(), nullptr, IID_PPV_ARGS(&l2));
            l2->Close();
            const uint16_t idx[4] = {0, 1, 2, 3};
            D3D12_RESOURCE_DESC ibd = vb->GetDesc();
            ibd.Width = 256;
            ComPtr<ID3D12Resource> ibuf, eiArgs;
            r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ibd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&ibuf));
            r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ibd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&eiArgs));
            void* m = nullptr;
            ibuf->Map(0, nullptr, &m);
            std::memcpy(m, idx, sizeof(idx));
            ibuf->Unmap(0, nullptr);
            const D3D12_DRAW_ARGUMENTS da{4, 2, 0, 0};
            eiArgs->Map(0, nullptr, &m);
            std::memcpy(m, &da, sizeof(da));
            eiArgs->Unmap(0, nullptr);
            D3D12_INDIRECT_ARGUMENT_DESC ead{};
            ead.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
            const D3D12_COMMAND_SIGNATURE_DESC esd{sizeof(D3D12_DRAW_ARGUMENTS), 1, &ead, 0};
            ComPtr<ID3D12CommandSignature> eiSig;
            r.device->CreateCommandSignature(&esd, nullptr, IID_PPV_ARGS(&eiSig));
            // A stereo pass into the colour and depth rooms (kind 0 DrawInstanced, 1 DrawIndexedInstanced, 2
            // ExecuteIndirect), recorded into `l` and closed, not submitted; the scene colour's whole-texture barrier
            // round trip after it (ALL_SUBRESOURCES).
            auto rec = [&](ID3D12GraphicsCommandList* l, ID3D12CommandAllocator* a, int kind) {
                a->Reset();
                l->Reset(a, pso.Get());
                const float clear[4] = {-1, -1, -1, -1};
                l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                l->ClearRenderTargetView(rtv, clear, 0, nullptr);
                l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                l->SetGraphicsRootSignature(root.Get());
                const float shift[4] = {};
                l->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                l->RSSetScissorRects(2, sc);
                l->RSSetViewports(2, v);
                l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                l->IASetVertexBuffers(0, 1, &vbv);
                if (kind == 1) {
                    const D3D12_INDEX_BUFFER_VIEW ibv{ibuf->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
                    l->IASetIndexBuffer(&ibv);
                    l->DrawIndexedInstanced(4, 2, 0, 0, 0);
                } else if (kind == 2) {
                    l->ExecuteIndirect(eiSig.Get(), 1, eiArgs.Get(), 0, nullptr, 0);
                } else {
                    l->DrawInstanced(4, 2, 0, 0);
                }
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                l->ResourceBarrier(1, &b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                l->ResourceBarrier(1, &b);
                l->Close();
            };
            auto submit = [&](ID3D12GraphicsCommandList* l) {
                ID3D12CommandList* lists[] = {l};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            auto tex_px = [&](ID3D12Resource* t, UINT& w, UINT& h) {  // (a focus texture, at rest in COMMON)
                const std::vector<uint8_t> b = read_sub0(r, t, D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                return f;
            };
            auto focus_geometry = [&](double density, uint32_t w, uint32_t h) {
                mv::Geometry x = g;
                x.eyeW = x.eyeH = kEye;
                mv::focus_size(x, density, 0);
                if (w) x.focusW = w, x.focusH = h, x.capped = false;
                return x;
            };
            char line[320];
            const uint64_t doubled0 = mv::count(mv::kDoubledDraws);

            // On, the size fits (density 1: 32 a view): nothing made, slice 1 as before.
            mv::frame_from(g, 1.0, 0);
            record(true);
            const int fitWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            const bool fitNone = !mv::focus_texture_of(colour.Get()) && !mv::focus_texture_of(depth.Get());
            const int fitErr = errors("focus textures: on, the size fits");
            const bool fitOk = fitNone && fitWrong == 0 && fitErr == 0;
            std::printf("d3d12 multiview gate focus-textures fits: made=%d slice1_wrong=%d errors=%d -> %s\n",
                        fitNone ? 0 : 1, fitWrong, fitErr, fitOk ? "PASS" : "CHECK (see the numbers)");
            check(fitOk, "focus textures: a size slice 1 holds makes nothing and draws as before");
            // Focus quality (the mod's render scale): drawn at the share of the size asked, focus textures even where
            // the drawn size fits slice 1; the output size published with the frame. Density 3 (96 a view) at 50%:
            // drawn 48, out 96; density 1 (32, fits slice 1) at 50%: drawn 16 in focus textures, out 32; at 100%: as
            // before (out = drawn). Control: ace_multiview_focus_upscale=0, the full size drawn.
            {
                auto sizes = [&](double density, float rs) {
                    mv::Geometry x = g;
                    x.renderScale = rs;
                    mv::frame_from(x, density, 0);
                    mv::Geometry now;
                    mv::geometry_latest(now);
                    uint32_t tw = 0, th = 0;
                    mv::focus_textures_size(tw, th);
                    char t[160];
                    std::snprintf(t, sizeof(t), "drawn=%ux%u out=%ux%u textures=%ux%u companion=%d", now.focusW,
                                  now.focusH, now.outW, now.outH, tw, th, now.companion ? 1 : 0);
                    return std::make_pair(now, std::string(t));
                };
                mv::focus_upscale_gate_open_for_tests(true);  // (no focus AA here: the sizes alone)
                const auto [half3, half3s] = sizes(3.0, 0.5f);
                const std::string onLine = log_last_here("focus upscale: on");
                const auto [half1, half1s] = sizes(1.0, 0.5f);
                const auto [full3, full3s] = sizes(3.0, 1.0f);
                mv::set_focus_quality_keys(false, true, true);
                const auto [off3, off3s] = sizes(3.0, 0.5f);
                const std::string offLine = log_last_here("focus upscale: off");
                mv::set_focus_quality_keys(true, true, true);
                sizes(1.0, 1.0f);  // (back to slice 1 for the gates below)
                mv::focus_upscale_gate_open_for_tests(false);
                const int qErr = errors("focus quality sizes");
                const bool qOk = half3.focusW == 48 && half3.focusH == 48 && half3.outW == 96 && half3.outH == 96 &&
                                 half3.companion && half1.focusW == 16 && half1.outW == 32 && half1.companion &&
                                 full3.focusW == 96 && full3.outW == 96 && full3.renderScale == 1.0f &&
                                 !onLine.empty() && !qErr;
                std::printf(
                    "d3d12 multiview gate focus quality sizes: 50%% at 96: %s; 50%% at 32: %s; 100%% at 96: %s; "
                    "errors=%d -> %s\n",
                    half3s.c_str(), half1s.c_str(), full3s.c_str(), qErr, qOk ? "PASS" : "CHECK (see the numbers)");
                std::printf("     log: %s\n     log: %s\n", onLine.c_str(), offLine.c_str());
                const bool ctl = off3.focusW == 96 && off3.outW == 96 &&
                                 offLine.find("ace_multiview_focus_upscale=0") != std::string::npos;
                std::printf(
                    "d3d12 multiview gate focus quality sizes control: ace_multiview_focus_upscale=0 at 50%%: "
                    "%s -> %s\n",
                    off3s.c_str(), ctl ? "FAIL as it must" : "CHECK (drawn smaller with the key off)");
                check(qOk && ctl,
                      "focus quality: drawn at the render scale's share in focus textures, the output size published; "
                      "100% and the key off draw the size asked");
            }
            // Focus quality's jitter and texture detail through the service's frames: at DLAA the constants are the
            // same bytes with every key and the eye's jitter known or not; at 50% (48 of 96) the slot carries our
            // shift (32 phases: 32 frames, 32 shifts), rows 2-5 moved with it, and 6.z -1 (eyes, flag 0, and
            // per-eye rows). Control: the key off at 50%, the game's jitter (no shift), and its line.
            {
                const float eyeJ[1][2] = {{0.2f, -0.1f}};  // (a constant eye jitter: its prediction exact)
                mv::focus_upscale_gate_open_for_tests(true);  // (no focus AA run here: below DLAA by the sizes alone)
                auto rows_now = [&](uint32_t view) {
                    std::vector<float> v(mv::kRows * 4);
                    float rr[mv::kRows * 4];
                    if (mv::slot_rows(view, rr)) std::memcpy(v.data(), rr, sizeof(rr));
                    return v;
                };
                auto dlaa = [&](bool keys, bool known) {
                    mv::set_focus_quality_keys(true, keys, keys);
                    mv::set_focus_aa_for_tests(known, 0);
                    mv::jitter_sequence_for_tests(1, eyeJ, 1, known ? 16 : 0);
                    mv::set_focus_mip_twins(keys);
                    mv::Geometry x = g;
                    x.renderScale = 1.0f;
                    mv::frame_from(x, 3.0, 0);
                    std::vector<float> all;
                    for (uint32_t v : {0u, 1u, 2u, 3u, 4u, 5u}) {
                        const std::vector<float> r1 = rows_now(v);
                        all.insert(all.end(), r1.begin(), r1.end());
                    }
                    return all;
                };
                const std::vector<float> dOff = dlaa(false, false), dOn = dlaa(true, true);
                const bool dSame =
                    dOff.size() == dOn.size() && std::memcmp(dOff.data(), dOn.data(), dOff.size() * sizeof(float)) == 0;
                mv::Geometry dg;
                mv::geometry_latest(dg);
                std::set<std::pair<float, float>> shifts;
                int rowsOff = 0, mipOff = 0, frames = 0;
                bool always = true;
                for (int k = 0; k < 32; ++k) {
                    mv::Geometry x = g;
                    x.renderScale = 0.5f;
                    mv::frame_from(x, 3.0, 0);
                    mv::Geometry now;
                    mv::geometry_latest(now);
                    always = always && now.coreShift && now.focusW == 48 && now.outW == 96;
                    shifts.insert({now.shift[0][0], now.shift[0][1]});
                    const std::vector<float> f1 = rows_now(1), p4 = rows_now(4), e0 = rows_now(0);
                    mv::Geometry plain = now;
                    plain.coreShift = false;
                    std::memset(plain.shift, 0, sizeof(plain.shift));
                    float base[mv::kRows * 4];
                    mv::remap_rows(plain, true, base);
                    const double wantX = base[10] - now.shift[0][0] * base[12],
                                 wantY = base[11] - now.shift[0][1] * base[13];
                    if (std::fabs(f1[10] - wantX) > 1e-4 || std::fabs(f1[11] - wantY) > 1e-4 ||
                        std::fabs(p4[10] - wantX) > 1e-4 || std::fabs(p4[11] - wantY) > 1e-4)
                        ++rowsOff;
                    if (f1[26] != -1.0f || e0[26] != -1.0f || p4[26] != -1.0f || f1[25] != 0.0f) ++mipOff;
                    ++frames;
                }
                const std::string jitLine = log_last_here("focus upscale: jitter: ours");
                const std::string mipLine = log_last_here("focus upscale: texture detail: focus");
                mv::set_focus_quality_keys(true, false, true);
                mv::Geometry x = g;
                x.renderScale = 0.5f;
                mv::frame_from(x, 3.0, 0);
                mv::Geometry keyOff;
                mv::geometry_latest(keyOff);
                const std::string keptLine = log_last_here("focus upscale: jitter: the game's kept");
                mv::set_focus_quality_keys(true, true, true);
                mv::set_focus_aa_for_tests(false, 0);
                mv::jitter_sequence_for_tests(1, eyeJ, 1, 0);
                mv::set_focus_mip_twins(false);
                mv::frame_from(g, 1.0, 0);  // (back to slice 1 for the gates below)
                mv::focus_upscale_gate_open_for_tests(false);
                const int jErr = errors("focus quality jitter and mip");
                const bool jOk = dSame && !dg.coreShift && always && frames == 32 && shifts.size() == 32 &&
                                 rowsOff == 0 && mipOff == 0 && !jitLine.empty() &&
                                 jitLine.find("32 phases") != std::string::npos && !mipLine.empty() && jErr == 0;
                std::printf(
                    "d3d12 multiview gate focus quality service: DLAA bytes same=%d (shift %d); 50%% x 32 frames: "
                    "shifted=%d distinct shifts=%zu rows 2-5 off=%d 6.z off=%d; errors=%d -> %s\n",
                    dSame, dg.coreShift, always, shifts.size(), rowsOff, mipOff, jErr,
                    jOk ? "PASS" : "CHECK (see the numbers)");
                std::printf("     log: %s\n     log: %s\n     log: %s\n", jitLine.c_str(), mipLine.c_str(),
                            keptLine.c_str());
                const bool jCtl =
                    !keyOff.coreShift && keptLine.find("ace_multiview_focus_jitter=0") != std::string::npos;
                std::printf(
                    "d3d12 multiview gate focus quality service control: ace_multiview_focus_jitter=0 at 50%%, "
                    "shift=%d "
                    "-> %s\n",
                    keyOff.coreShift, jCtl ? "FAIL as it must" : "CHECK (shifted with the key off)");
                check(jOk && jCtl,
                      "focus quality: DLAA's constants unchanged; at 50% our 32-phase shift with rows 2-5 and 6.z -1");
            }

            // On, the size doesn't fit (density 3: 96 a view, the eye 64): textures of 192x96 per room, every stereo
            // draw split; each kind of draw compared with the focus views computed directly at 96x96.
            mv::frame_from(g, 3.0, 0);
            uint32_t fw = 0, fh = 0;
            mv::focus_textures_size(fw, fh);
            ComPtr<ID3D12Resource> ct = mv::focus_texture_of(colour.Get()), dt = mv::focus_texture_of(depth.Get());
            const mv::Geometry big = focus_geometry(3.0, fw, fh), capped = focus_geometry(3.0, 0, 0);
            const bool made = ct && dt && fw == 96 && fh == 96 && ct->GetDesc().Width == 192 &&
                              ct->GetDesc().DepthOrArraySize == 1 && mv::count(mv::kFocusTexturesMade) >= 1;
            const char* kinds[3] = {"DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect"};
            int kindWrong[3] = {-1, -1, -1}, kindEyes[3] = {-1, -1, -1}, kindErr[3] = {0, 0, 0}, controlWrong = 0;
            int depthWrong = -1;
            for (int k = 0; k < 3 && made; ++k) {
                rec(r.list.Get(), r.allocator.Get(), k);
                submit(r.list.Get());
                UINT w = 0, h = 0;
                const std::vector<float> px = tex_px(ct.Get(), w, h);
                kindWrong[k] = w == 2 * fw && h == fh ? wrong_focus_in(px, w, h, big) : -1;
                kindEyes[k] = wrong_eyes();
                kindErr[k] = errors(kinds[k]);
                if (k == 0) {
                    controlWrong = wrong_focus_in(px, w, h, capped);  // (the capped size's reference: must not match)
                    // The depth texture: 0.5 where a focus view's square was drawn (the colour says where), 1 elsewhere.
                    UINT dw = 0, dh = 0;
                    const std::vector<uint8_t> db = read_sub0(r, dt.Get(), D3D12_RESOURCE_STATE_COMMON, 4, dw, dh);
                    depthWrong = 0;
                    for (UINT i = 0; i < dw * dh && dw == w && dh == h; ++i) {
                        float z;
                        std::memcpy(&z, &db[size_t(i) * 4], 4);
                        depthWrong += z == (px[size_t(i) * 4] != -1.0f ? 0.5f : 1.0f) ? 0 : 1;
                    }
                }
            }
            const bool kindsOk = made && kindWrong[0] == 0 && kindWrong[1] == 0 && kindWrong[2] == 0 && !kindEyes[0] &&
                                 !kindEyes[1] && !kindEyes[2] && !kindErr[0] && !kindErr[1] && !kindErr[2] &&
                                 depthWrong == 0 && mv::count(mv::kDoubledDraws) == doubled0 + 1;
            std::snprintf(
                line, sizeof(line),
                "made=%d size=%ux%u draw=%d/%d indexed=%d/%d indirect=%d/%d (focus/eyes wrong) depth_wrong=%d "
                "errors=%d,%d,%d doubled_since=%llu",
                made, fw, fh, kindWrong[0], kindEyes[0], kindWrong[1], kindEyes[1], kindWrong[2], kindEyes[2],
                depthWrong, kindErr[0], kindErr[1], kindErr[2],
                static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - doubled0));
            std::printf("d3d12 multiview gate focus-textures draws: %s -> %s\n", line,
                        kindsOk ? "PASS" : "CHECK (see the numbers)");
            std::printf(
                "d3d12 multiview gate focus-textures draws control: the capped size's reference, %d wrong -> %s\n",
                controlWrong, controlWrong > 0 ? "FAIL as it must" : "CHECK (it matched)");
            check(kindsOk && controlWrong > 0,
                  "focus textures: draws, indexed draws and ExecuteIndirect split into 96x96 focus views, exact; the "
                  "eyes as drawn; depth written; no doubled draw; no debug layer error");
