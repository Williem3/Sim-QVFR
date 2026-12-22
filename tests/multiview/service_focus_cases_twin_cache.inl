// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. The focus texture cases run near the end of the session, the twin cache on disk, lifetimes and the memory
// guard over frames.
    // Focus textures: two render targets, overlapping draws at different depths, then a read-only depth pass; the eyes
    // and both focus textures compared with a reference worked out at the focus views' own size (run near the end: its
    // pipelines and room would move the absolute counts checked before then).
    auto focus_textures_cases = [&]() {
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        constexpr char kDepthVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, shift.z, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
        constexpr char kTwoPs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct POut { float4 a : SV_Target0; float4 b : SV_Target1; };
POut main(float4 pos : SV_Position) {
    POut o;
    o.a = float4(pos.xy, shift.w, 1.0);
    o.b = float4(pos.yx, shift.w, 2.0);
    return o;
})";
        mv::set_focus_textures(true);
        mv::focus_textures_settle_ms(0);
        const auto dvs = dxil::compile_hlsl(kDepthVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        const auto tps = dxil::compile_hlsl(kTwoPs, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC two = pd;
        two.VS = {dvs.data(), dvs.size()};
        two.PS = {tps.data(), tps.size()};
        two.NumRenderTargets = 2;
        two.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        two.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC ro = two;  // (the read-only depth pass: tested, not written)
        ro.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        const uint64_t twins0 = mv::count(mv::kTwinsMade), flags0 = mv::focus_cull_counts().flagTwins;
        ComPtr<ID3D12PipelineState> twoPso, roPso;
        r.device->CreateGraphicsPipelineState(&two, IID_PPV_ARGS(&twoPso));
        r.device->CreateGraphicsPipelineState(&ro, IID_PPV_ARGS(&roPso));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((mv::count(mv::kTwinsMade) < twins0 + 2 || mv::focus_cull_counts().flagTwins < flags0 + 2) &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const bool twinsMade =
            mv::count(mv::kTwinsMade) >= twins0 + 2 && mv::focus_cull_counts().flagTwins >= flags0 + 2;
        // The second target: another room of the atlas's size; its focus texture made with the set.
        D3D12_RESOURCE_DESC bdesc = colour->GetDesc();
        ComPtr<ID3D12Resource> colourB;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bdesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&colourB));
        ComPtr<ID3D12DescriptorHeap> rh, dh;
        D3D12_DESCRIPTOR_HEAP_DESC hd2{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
        r.device->CreateDescriptorHeap(&hd2, IID_PPV_ARGS(&rh));
        hd2.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        r.device->CreateDescriptorHeap(&hd2, IID_PPV_ARGS(&dh));
        const UINT rstep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV),
                   dstep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        D3D12_CPU_DESCRIPTOR_HANDLE rts[2] = {rh->GetCPUDescriptorHandleForHeapStart(),
                                              rh->GetCPUDescriptorHandleForHeapStart()};
        rts[1].ptr += rstep;
        D3D12_CPU_DESCRIPTOR_HANDLE dsvW = dh->GetCPUDescriptorHandleForHeapStart(), dsvR = dsvW;
        dsvR.ptr += dstep;
        D3D12_RENDER_TARGET_VIEW_DESC rv2{};
        rv2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rv2.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        r.device->CreateRenderTargetView(colour.Get(), &rv2, rts[0]);
        r.device->CreateRenderTargetView(colourB.Get(), &rv2, rts[1]);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv2{};
        dv2.Format = DXGI_FORMAT_D32_FLOAT;
        dv2.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        r.device->CreateDepthStencilView(depth.Get(), &dv2, dsvW);
        dv2.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
        r.device->CreateDepthStencilView(depth.Get(), &dv2, dsvR);
        // The squares (clip -0.5..0 moved by dx, dy) at depth z, their pixels tagged `tag`; the last one drawn by the
        // read-only pass.
        struct Sq {
            float dx, dy, z, tag;
        };
        const Sq sq[4] = {{0, 0, 0.6f, 1}, {0.2f, 0.2f, 0.4f, 2}, {-0.2f, 0.15f, 0.8f, 3}, {0.1f, -0.2f, 0.7f, 4}};
        auto pass = [&](bool readOnly) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), twoPso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(2, rts, FALSE, &dsvW);
            r.list->ClearRenderTargetView(rts[0], clear, 0, nullptr);
            r.list->ClearRenderTargetView(rts[1], clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsvW, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            r.list->RSSetScissorRects(2, sc);
            r.list->RSSetViewports(2, v);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
            r.list->IASetVertexBuffers(0, 1, &vbv);
            for (int i = 0; i < 3; ++i) {
                r.list->SetGraphicsRoot32BitConstants(0, 4, &sq[i], 0);
                r.list->DrawInstanced(4, 2, 0, 0);
            }
            if (readOnly) {
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                D3D12_RESOURCE_STATE_DEPTH_READ};
                r.list->ResourceBarrier(1, &b);
                r.list->OMSetRenderTargets(2, rts, FALSE, &dsvR);
                r.list->SetPipelineState(roPso.Get());
                r.list->SetGraphicsRoot32BitConstants(0, 4, &sq[3], 0);
                r.list->DrawInstanced(4, 2, 0, 0);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
            }
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        // The reference at a pixel of eye NDC (nx, ny): the tag and depth left by the draws (the read-only one tested,
        // never written; `noTest`: the control, the depth test left out).
        auto expect = [&](double nx, double ny, bool readOnly, bool noTest, float& depthOut) {
            float tag = -1, z = 1;
            for (int i = 0; i < (readOnly ? 4 : 3); ++i) {
                const bool in = nx > -0.5 + sq[i].dx && nx < sq[i].dx && ny > -0.5 + sq[i].dy && ny < sq[i].dy;
                if (!in || (!noTest && !(sq[i].z < z))) continue;
                tag = sq[i].tag;
                if (i < 3) z = sq[i].z;
            }
            depthOut = z;
            return tag;
        };
        // Wrong pixels of target `t` (0: pos.xy; 1: pos.yx) in an eye atlas slice (focus null) or a focus texture.
        auto wrong_in = [&](const std::vector<float>& px, UINT w, UINT h, const mv::Geometry* f, int t, bool readOnly,
                            bool noTest) {
            int wrong = 0;
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    double nx, ny, ex, ey;
                    if (f) {
                        const int e = x < f->focusW ? 0 : x < 2 * f->focusW ? 1 : -1;
                        if (e < 0 || y >= f->focusH) continue;
                        const double fx = (x - e * f->focusW + 0.5) / f->focusW * 2 - 1,
                                     fy = 1 - (y + 0.5) / f->focusH * 2;
                        nx = f->centre[e][0] + f->box * fx, ny = f->centre[e][1] + f->box * fy;
                        ex = e * kEye + (nx + 1) * kEye / 2, ey = (1 - ny) * kEye / 2;
                    } else {
                        const UINT e = x / kEye;
                        nx = (x - e * kEye + 0.5) / kEye * 2 - 1, ny = 1 - (y + 0.5) / kEye * 2;
                        ex = x + 0.5, ey = y + 0.5;
                    }
                    float z = 1;
                    const float tag = expect(nx, ny, readOnly, noTest, z);
                    const float* c = &px[(size_t(y) * w + x) * 4];
                    const double a = t ? ey : ex, b = t ? ex : ey;
                    const bool ok = tag < 0 ? c[0] == -1.0f
                                            : close_to(c[0], a, 1e-2) && close_to(c[1], b, 1e-2) && c[2] == tag &&
                                                  c[3] == float(t + 1);
                    wrong += ok ? 0 : 1;
                }
            return wrong;
        };
        mv::Geometry big = g;
        big.eyeW = big.eyeH = kEye;
        mv::focus_size(big, 3.0, 0);
        mv::Geometry capped = big;
        mv::frame_from(g, 3.0, 0);
        uint32_t fw = 0, fh = 0;
        mv::focus_textures_size(fw, fh);
        big.focusW = fw, big.focusH = fh, big.capped = false;
        ComPtr<ID3D12Resource> ta = mv::focus_texture_of(colour.Get()), tb = mv::focus_texture_of(colourB.Get()),
                               td2 = mv::focus_texture_of(depth.Get());
        int wrong[2][3] = {{-1, -1, -1}, {-1, -1, -1}}, eyes[2][2] = {{-1, -1}, {-1, -1}}, errs[2] = {-1, -1};
        int ctlCapped = 0, ctlNoTest = 0, ctlReadOnlyIgnored = 0;
        for (int ro2 = 0; ro2 < 2 && ta && tb && td2 && twinsMade; ++ro2) {
            pass(ro2 != 0);
            pass(ro2 != 0);  // (the second recording: every twin bound since the first)
            UINT w = 0, h = 0;
            auto floats = [&](ID3D12Resource* t2, UINT bpp) {
                const std::vector<uint8_t> b = read_sub0(r, t2, D3D12_RESOURCE_STATE_COMMON, bpp, w, h);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                return f;
            };
            const std::vector<float> pa = floats(ta.Get(), 16), pb = floats(tb.Get(), 16), pz = floats(td2.Get(), 4);
            wrong[ro2][0] = wrong_in(pa, w, h, &big, 0, ro2 != 0, false);
            wrong[ro2][1] = wrong_in(pb, w, h, &big, 1, ro2 != 0, false);
            int zWrong = 0;  // (the depth texture: the three written draws' depth, never the read-only one's)
            for (UINT y = 0; y < fh; ++y)
                for (UINT x = 0; x < 2 * fw; ++x) {
                    const int e = x < fw ? 0 : 1;
                    const double fx = (x - e * fw + 0.5) / fw * 2 - 1, fy = 1 - (y + 0.5) / fh * 2;
                    float z = 1;
                    expect(big.centre[e][0] + big.box * fx, big.centre[e][1] + big.box * fy, ro2 != 0, false, z);
                    zWrong += pz[size_t(y) * w + x] == z ? 0 : 1;
                }
            wrong[ro2][2] = zWrong;
            eyes[ro2][0] = wrong_in(read_slice(r, colour.Get(), 0), kAtlasW, kEye, nullptr, 0, ro2 != 0, false);
            eyes[ro2][1] = wrong_in(read_slice(r, colourB.Get(), 0), kAtlasW, kEye, nullptr, 1, ro2 != 0, false);
            errs[ro2] = errors(ro2 ? "focus textures: read-only depth" : "focus textures: two targets, depth test");
            if (ro2) {
                ctlCapped = wrong_in(pa, w, h, &capped, 0, true, false);
                ctlNoTest = wrong_in(pa, w, h, &big, 0, true, true);
                ctlReadOnlyIgnored = wrong_in(pa, w, h, &big, 0, false, false);  // (as if the last draw were left out)
            }
        }
        const bool depthOk = twinsMade && wrong[0][0] == 0 && wrong[0][1] == 0 && wrong[0][2] == 0 && eyes[0][0] == 0 &&
                             eyes[0][1] == 0 && errs[0] == 0;
        const bool roOk = wrong[1][0] == 0 && wrong[1][1] == 0 && wrong[1][2] == 0 && eyes[1][0] == 0 &&
                          eyes[1][1] == 0 && errs[1] == 0;
        std::printf(
            "d3d12 multiview gate focus-textures targets-depth: twins=%d size=%ux%u target0/target1/depth wrong "
            "%d/%d/%d eyes %d/%d errors=%d -> %s\n",
            twinsMade, fw, fh, wrong[0][0], wrong[0][1], wrong[0][2], eyes[0][0], eyes[0][1], errs[0],
            depthOk ? "PASS" : "CHECK (see the numbers)");
        std::printf(
            "d3d12 multiview gate focus-textures read-only-depth: target0/target1/depth wrong %d/%d/%d eyes %d/%d "
            "errors=%d -> %s\n",
            wrong[1][0], wrong[1][1], wrong[1][2], eyes[1][0], eyes[1][1], errs[1], roOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate focus-textures targets-depth control: the capped size %d, no depth test %d, the "
            "read-only draw left out %d wrong -> %s\n",
            ctlCapped, ctlNoTest, ctlReadOnlyIgnored,
            ctlCapped > 0 && ctlNoTest > 0 && ctlReadOnlyIgnored > 0 ? "FAIL as it must" : "CHECK (one matched)");
        check(depthOk && roOk && ctlCapped > 0 && ctlNoTest > 0 && ctlReadOnlyIgnored > 0,
              "focus textures: two render targets, overlapping draws' depth test and a read-only depth pass drawn "
              "into the focus textures at their size, exact; the eyes as drawn");
        {  // The upscaler's path (stage 3) with a set: colour, depth and a second target (as the vectors) copied out of
            // their focus textures at the focus views' size, our image handed back into the colour's focus texture.
            // Controls: the rect at the capped size (slice 1's) reads other pixels; slice 1 isn't handed out.
            mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
            const D3D12_HEAP_PROPERTIES dh2{D3D12_HEAP_TYPE_DEFAULT};
            auto tex = [&](UINT w2, UINT h2, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl) {
                ComPtr<ID3D12Resource> t;
                const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w2, h2, 1, 1, f, {1, 0},
                                            D3D12_TEXTURE_LAYOUT_UNKNOWN,       fl};
                r.device->CreateCommittedResource(&dh2, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&t));
                return t;
            };
            auto floats_of = [&](ID3D12Resource* t2, UINT bpp, UINT& w2, UINT& h2) {
                const std::vector<uint8_t> b = read_sub0(r, t2, D3D12_RESOURCE_STATE_COMMON, bpp, w2, h2);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                return f;
            };
            ID3D12Resource* in[3] = {colour.Get(), depth.Get(), colourB.Get()};
            ID3D12Resource* comps[3] = {ta.Get(), td2.Get(), tb.Get()};
            const UINT bpps[3] = {16, 4, 16};
            const DXGI_FORMAT oursFmt[3] = {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32_FLOAT,
                                            DXGI_FORMAT_R32G32B32A32_FLOAT};
            ComPtr<ID3D12Resource> ours[3][2], ctl = tex(fw, fh, oursFmt[0], D3D12_RESOURCE_FLAG_NONE);
            for (int i = 0; i < 3; ++i)
                for (int e = 0; e < 2; ++e) ours[i][e] = tex(fw, fh, oursFmt[i], D3D12_RESOURCE_FLAG_NONE);
            errors("focus textures: before the upscaler");
            mv::FocusSource src[3]{};
            bool got[3] = {}, keyed = true, sized = true;
            int copied = 0;
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            for (int i = 0; i < 3; ++i) {
                got[i] = mv::focus_source(r.list.Get(), in[i], src[i]);
                keyed = keyed && got[i] && src[i].room == comps[i] && src[i].key == in[i] && src[i].subresource == 0 &&
                        src[i].stateFrom == 1;
                for (int e = 0; e < 2; ++e) {
                    sized = sized && src[i].rect[e][2] == fw && src[i].rect[e][3] == fh &&
                            src[i].rect[e][0] == UINT(e) * fw;
                    copied +=
                        mv::focus_copy(r.list.Get(), src[i], e, ours[i][e].Get(), D3D12_RESOURCE_STATE_COMMON) > 0;
                }
            }
            mv::FocusSource capSrc = src[0];  // (control: eye 1's rect where slice 1 holds it, the capped size)
            capSrc.rect[1][0] = capped.focusW, capSrc.rect[1][2] = capped.focusW, capSrc.rect[1][3] = capped.focusH;
            mv::focus_copy(r.list.Get(), capSrc, 1, ctl.Get(), D3D12_RESOURCE_STATE_COMMON);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            // Each copy against its focus texture at the rect (bounds from the textures read).
            int wrongIn[3] = {}, ctlWrong = 0;
            for (int i = 0; i < 3; ++i) {
                UINT cw = 0, chh = 0;
                const std::vector<float> c = floats_of(comps[i], bpps[i], cw, chh);
                const UINT ch = bpps[i] / 4;
                for (int e = 0; e < 2; ++e) {
                    UINT ow = 0, oh = 0;
                    const std::vector<float> o = floats_of(ours[i][e].Get(), bpps[i], ow, oh);
                    if (ow != fw || oh != fh || c.size() < size_t(cw) * chh * ch) {
                        ++wrongIn[i];
                        continue;
                    }
                    for (UINT y = 0; y < oh && y < chh; ++y)
                        for (UINT x = 0; x < ow && e * fw + x < cw; ++x)
                            for (UINT k = 0; k < ch; ++k)
                                wrongIn[i] +=
                                    o[(size_t(y) * ow + x) * ch + k] != c[(size_t(y) * cw + e * fw + x) * ch + k];
                }
                if (i == 0) {
                    UINT ow = 0, oh = 0;
                    const std::vector<float> o = floats_of(ctl.Get(), 16, ow, oh);
                    for (UINT y = 0; y < oh && y < chh; ++y)
                        for (UINT x = 0; x < ow && fw + x < cw; ++x)
                            ctlWrong += o[(size_t(y) * ow + x) * 4] != c[(size_t(y) * cw + fw + x) * 4];
                }
            }
            // The hand-back: our image (a cleared render target, fw x fh) into eye 1 of the colour's focus texture.
            ComPtr<ID3D12Resource> up = tex(fw, fh, oursFmt[0], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            ComPtr<ID3D12DescriptorHeap> uh;
            D3D12_DESCRIPTOR_HEAP_DESC uhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&uhd, IID_PPV_ARGS(&uh));
            r.device->CreateRenderTargetView(up.Get(), &rv2, uh->GetCPUDescriptorHandleForHeapStart());
            UINT bw = 0, bh = 0;
            const std::vector<float> before = floats_of(ta.Get(), 16, bw, bh);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER ub{};
            ub.Transition = {up.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
            r.list->ResourceBarrier(1, &ub);
            const float upv[4] = {7, 8, 9, 10};
            r.list->ClearRenderTargetView(uh->GetCPUDescriptorHandleForHeapStart(), upv, 0, nullptr);
            const int handed =
                mv::focus_hand_back(r.list.Get(), colour.Get(), 1, up.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            std::swap(ub.Transition.StateBefore, ub.Transition.StateAfter);
            r.list->ResourceBarrier(1, &ub);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            UINT aw = 0, ah = 0;
            const std::vector<float> after = floats_of(ta.Get(), 16, aw, ah);
            int handWrong = aw == bw && ah == bh ? 0 : 1, keptWrong = 0;
            for (UINT y = 0; y < ah && !handWrong; ++y)
                for (UINT x = 0; x < aw; ++x)
                    for (int k = 0; k < 4; ++k) {
                        const size_t at = (size_t(y) * aw + x) * 4 + k;
                        if (x >= fw && x < 2 * fw && y < fh)
                            handWrong += after[at] != upv[k];
                        else
                            keptWrong += after[at] != before[at];
                    }
            const int upErr = errors("focus textures: upscaler");
            const bool upOk = keyed && sized && copied == 6 && !wrongIn[0] && !wrongIn[1] && !wrongIn[2] &&
                              handed == 1 && !handWrong && !keptWrong && upErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures upscaler: sources %d%d%d keyed=%d rects %ux%u=%d copied=%d wrong "
                "colour %d depth %d vectors %d, hand-back=%d wrong %d (the rest changed %d), errors=%d -> %s\n",
                got[0], got[1], got[2], keyed, fw, fh, sized, copied, wrongIn[0], wrongIn[1], wrongIn[2], handed,
                handWrong, keptWrong, upErr, upOk ? "PASS" : "CHECK (see the numbers)");
            std::printf(
                "d3d12 multiview gate focus-textures upscaler control: eye 1 read at slice 1's capped rect (%ux%u at "
                "%u), %d wrong -> %s\n",
                capped.focusW, capped.focusH, capped.focusW, ctlWrong, ctlWrong > 0 ? "FAIL as it must" : "CHECK");
            check(upOk && ctlWrong > 0,
                  "focus textures: the upscaler's inputs out of the focus textures at their size, its hand-back in");
            mv::set_stages(0, true);
        }
        {  // Per-eye draws (stage 2): each eye's draw made again into its focus view, in the focus texture.
            mv::set_stages(mv::kStagePost | mv::kStagePerEye, true);
            const auto vs1 =
                dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
            one.VS = {vs1.data(), vs1.size()};
            ComPtr<ID3D12PipelineState> eyePso;
            r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&eyePso));
            auto eyes_pass = [&]() {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), eyePso.Get());
                const float clear[4] = {-1, -1, -1, -1};
                r.list->OMSetRenderTargets(1, &rts[0], FALSE, &dsvW);
                r.list->ClearRenderTargetView(rts[0], clear, 0, nullptr);
                r.list->ClearDepthStencilView(dsvW, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                r.list->SetGraphicsRootSignature(root.Get());
                const float shift[4] = {};
                r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                r.list->IASetVertexBuffers(0, 1, &vbv);
                for (int e = 0; e < 2; ++e) {
                    const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                    const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                    r.list->RSSetViewports(1, &v);
                    r.list->RSSetScissorRects(1, &sc);
                    r.list->DrawInstanced(4, 1, 0, 0);
                }
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            const uint64_t pe0 = mv::count(mv::kPerEyeDoubled);
            for (int f = 0; f < 60 && mv::count(mv::kPerEyeDoubled) == pe0; ++f) {
                eyes_pass();
                mv::frame_from(g, 3.0, 0);
                if (mv::count(mv::kPerEyeDoubled) == pe0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            const uint64_t pe1 = mv::count(mv::kPerEyeDoubled);
            eyes_pass();
            const bool doubled = mv::count(mv::kPerEyeDoubled) == pe1 + 2 && pe1 > pe0;
            UINT w = 0, h = 0;
            int peWrong = -1, peCtl = 0;
            if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(colour.Get())) {
                const std::vector<uint8_t> b = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                peWrong = wrong_focus_in(f, w, h, big);
                peCtl = wrong_focus_in(f, w, h, capped);
            }
            const int peErr = errors("focus textures: per-eye draws");
            const bool peOk = doubled && peWrong == 0 && peErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures per-eye: made again=%llu focus wrong=%d (%ux%u) errors=%d -> %s\n",
                static_cast<unsigned long long>(mv::count(mv::kPerEyeDoubled) - pe1), peWrong, w, h, peErr,
                peOk ? "PASS" : "CHECK (see the numbers)");
            std::printf("d3d12 multiview gate focus-textures per-eye control: the capped size, %d wrong -> %s\n", peCtl,
                        peCtl > 0 ? "FAIL as it must" : "CHECK (it matched)");
            check(peOk && peCtl > 0, "focus textures: per-eye draws made again into the focus texture at its size");
            mv::set_stages(0, true);
        }
        {  // All or nothing: an upscaler that can't take the focus textures (its texture of a format the focus texture
            // doesn't copy into) refuses them: the next frames draw every focus view in slice 1 at its capped size,
            // said once; another asked size tries them again. Control: the same frame without the refusal keeps them.
            mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
            mv::frame_from(g, 3.0, 0);
            const bool keptBefore = mv::focus_texture_of(colour.Get()) != nullptr;
            const int said0 = log_count_here("focus textures: off: a reader can't take them");
            ComPtr<ID3D12Resource> bad;
            const D3D12_HEAP_PROPERTIES bh{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                         0,
                                         64,
                                         64,
                                         1,
                                         1,
                                         DXGI_FORMAT_R8G8B8A8_UNORM,
                                         {1, 0},
                                         D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                         D3D12_RESOURCE_FLAG_NONE};
            r.device->CreateCommittedResource(&bh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&bad));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            mv::FocusSource rs{};
            const bool sourced = mv::focus_source(r.list.Get(), colour.Get(), rs);
            const int badCopy = mv::focus_copy(r.list.Get(), rs, 0, bad.Get(), D3D12_RESOURCE_STATE_COMMON);
            r.list->Close();
            mv::frame_from(g, 3.0, 0);
            mv::frame_from(g, 3.0, 0);
            uint32_t rw = 0, rh2 = 0;
            mv::focus_textures_size(rw, rh2);
            const bool dropped = !mv::focus_texture_of(colour.Get()) && rw == 0;
            const int said = log_count_here("focus textures: off: a reader can't take them") - said0;
            mv::Geometry now{};
            mv::geometry_latest(now);
            const bool cappedWhole = now.capped && !now.companion && now.focusW == capped.focusW;
            mv::frame_from(g, 2.9, 0);  // (another asked size: tried again)
            const bool again = mv::focus_texture_of(colour.Get()) != nullptr;
            const bool rfOk = keptBefore && sourced && badCopy == 0 && dropped && said == 1 && cappedWhole && again;
            std::printf(
                "d3d12 multiview gate focus-textures refused: set before=%d source=%d copy=%d set after=%d (%ux%u) "
                "capped slice 1 whole=%d (%ux%u) its line=%d, another size made again=%d -> %s\n",
                keptBefore, sourced, badCopy, !dropped, rw, rh2, cappedWhole, now.focusW, now.focusH, said, again,
                rfOk ? "PASS" : "CHECK (see the numbers)");
            std::printf("     log: %s\n", log_last("focus textures: off: a reader can't take them").c_str());
            std::printf("d3d12 multiview gate focus-textures refused control: no refusal, the set kept=%d -> %s\n",
                        keptBefore, keptBefore ? "FAIL as it must (no fallback without a refusal)" : "CHECK");
            check(rfOk, "focus textures: an upscaler that can't take them sends every focus view to capped slice 1");
            // A refusal by a list of the old set, in the frame the asked size changes, leaves the new set in use.
            // Control: the epoch check off, the new set refused for the old one's failure.
            auto late_refusal = [&](double from, double to, bool anyEpoch, uint32_t& newW, bool& kept) {
                mv::focus_textures_refuse_any_epoch(anyEpoch);
                mv::frame_from(g, from, 0);
                mv::frame_from(g, from, 0);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);  // (takes the set made for `from`)
                mv::FocusSource os{};
                const bool src = mv::focus_source(r.list.Get(), colour.Get(), os);
                uint32_t ow = 0, oh = 0, nh = 0;
                mv::focus_textures_size(ow, oh);
                mv::frame_from(g, to, 0);  // (a new set at another size)
                mv::focus_textures_size(newW, nh);
                const int c = src ? mv::focus_copy(r.list.Get(), os, 0, bad.Get(), D3D12_RESOURCE_STATE_COMMON) : -1;
                r.list->Close();
                mv::frame_from(g, to, 0);
                mv::frame_from(g, to, 0);
                uint32_t kw = 0, kh = 0;
                mv::focus_textures_size(kw, kh);
                kept = src && c == 0 && newW && newW != ow && kw == newW && mv::focus_texture_of(colour.Get());
                mv::focus_textures_refuse_any_epoch(false);
            };
            const int ign0 = log_count_here("focus textures: a refusal by a list of set");
            uint32_t lw = 0, cw = 0;
            bool lateKept = false, ctlKept = true;
            late_refusal(3.0, 2.8, false, lw, lateKept);
            const int ignored = log_count_here("focus textures: a refusal by a list of set") - ign0;
            late_refusal(3.0, 2.7, true, cw, ctlKept);
            mv::frame_from(g, 2.6, 0);  // (the control's refusal let go)
            const bool lateOk = lateKept && ignored >= 1;
            std::printf(
                "d3d12 multiview gate focus-textures late refusal: new set %u wide kept=%d ignored lines=%d -> %s\n",
                lw, lateKept, ignored, lateOk ? "PASS" : "CHECK (see the numbers)");
            std::printf("     log: %s\n", log_last_here("focus textures: a refusal by a list of set").c_str());
            std::printf(
                "d3d12 multiview gate focus-textures late refusal control: epoch check off, new set %u wide kept=%d -> "
                "%s\n",
                cw, ctlKept, !ctlKept ? "FAIL as it must" : "CHECK (kept without the check)");
            check(lateOk && !ctlKept, "focus textures: a refusal of the old set leaves the new set in use");
            mv::set_stages(0, true);
        }
        mv::set_focus_textures(false);
        mv::focus_textures_settle_ms(500);
        mv::frame_from(g, 1.0, 0);
        ftDoubled += mv::count(mv::kDoubledDraws) - d0;
    };

    // The disk cache: the same shaders again come from it.
    const mv::TwinShaders t = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache);
    check(t.fromCache && !t.vs.empty() && !t.ps.empty(),
          "twin cache: the same pipeline's shaders read back from the disk cache");
    const std::string key = mv::twin_cache_key(pd.VS, pd.PS, 999, 0);
    check(key != mv::twin_cache_key(pd.VS, pd.PS, 998, 0) &&
              key != mv::twin_cache_key(pd.VS, pd.PS, 999, 0, mv::kTwinRewriteVersion + 1) &&
              key != mv::twin_cache_key(pd.VS, D3D12_SHADER_BYTECODE{}, 999, 0),
          "twin cache: the key changes with the options, the rewrite's version and the shaders");
    {   // Texture detail per view: its own cache files (a sidecar says whether the PS carries the bias), the old names
        // unchanged without it; the bias clamped to 0-4 into row 6.y / 6.z.
        const std::string biasKey =
            mv::twin_cache_key(pd.VS, pd.PS, 999, 0, mv::kTwinRewriteVersion, false, false, false, true);
        const mv::TwinShaders b1 = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache, false, false, false, true);
        const mv::TwinShaders b2 = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache, false, false, false, true);
        float rows[mv::kRows * 4] = {};
        mv::periphery_mip_rows(rows, 9.0f, std::nanf(""));
        const float neg = mv::periphery_mip_clamp(-1.0f);
        const bool ok = biasKey != key && key == mv::twin_cache_key(pd.VS, pd.PS, 999, 0) && b1.why.empty() &&
                        !b1.fromCache && b2.fromCache && b1.biased == b2.biased &&
                        b1.biasedSamples == b2.biasedSamples && b1.biasWhy == b2.biasWhy && rows[25] == 4.0f &&
                        rows[26] == 0.0f && neg == 0.0f;
        std::printf(
            "d3d12 multiview gate periphery-mip cache: key own=%d old kept=%d; made biased=%d samples=%d why=\"%s\"; "
            "cache hit=%d same=%d; rows clamp 9->%.0f NaN->%.0f -1->%.0f -> %s\n",
            biasKey != key, key == mv::twin_cache_key(pd.VS, pd.PS, 999, 0), b1.biased, b1.biasedSamples,
            b1.biasWhy.c_str(), b2.fromCache, b1.biased == b2.biased && b1.biasedSamples == b2.biasedSamples, rows[25],
            rows[26], neg, ok ? "PASS" : "CHECK");
        check(ok, "periphery mip: its own cache files with the bias state beside them; the bias clamped to 0-4");
    }
    int leftovers = 0;
    for (const auto& f : std::filesystem::directory_iterator(cache, ec))
        leftovers += f.path().wstring().find(L".tmp") != std::wstring::npos ? 1 : 0;
    check(leftovers == 0, "twin cache: written whole (no temporary file left)");

    // Lifetimes: a pipeline made again (its twin from the cache) then released lets its twin go; the room texture
    // released drops its record and views.
    {
        ComPtr<ID3D12PipelineState> again;
        r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&again));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsMade) < 2 + grpTwins && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint64_t hitsAgain = 0, missesAgain = 0;
        mv::twin_queue(hitsAgain, missesAgain);
        check(hitsAgain - grpHits == 1 && missesAgain - grpMisses == 1,
              "twin cache: the same shaders made again are queued as a disk-cache hit (first in the queue)");
        const uint64_t before = mv::count(mv::kTwinsDropped);
        again.Reset();
        check(mv::count(mv::kTwinsMade) == 2 + grpTwins && mv::count(mv::kTwinsFromCache) >= 1 &&
                  mv::count(mv::kTwinsDropped) == before + 1,
              "lifetime: a released game pipeline's twin goes with it");
    }
    // The image's serial: unchanged until the game's passes copy new focus views (the compositor's stale-image rule).
    {
        const uint64_t first = mv::debug_serial();
        ID3D12Resource* again = nullptr;
        D3D12_RESOURCE_STATES againState{};
        mv::debug_image(again, againState);
        const uint64_t same = mv::debug_serial();
        record(true);
        mv::debug_image(again, againState);
        const uint64_t next = mv::debug_serial();
        check(first > 0 && same == first && next > first,
              "debug compose: the image's serial stays without a new pass, and moves with one");
    }
    // The guard in the service: at 99% of the budget (past the guard) the focus views stay on; over the budget itself
    // it sheds (nothing new of ours) and the focus views STAY on, slice 1 right; under 97% for its restore time it
    // restores. Control: the guard at 0, over the budget nothing is shed.
    {
        constexpr uint64_t kMB = 1ull << 20;
        auto frames = [&](double seconds) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
            while (std::chrono::steady_clock::now() < until) {
                mv::frame_from(g, 1.0, 0);
                record(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        };
        mv::vram_guard_reset();
        mv::vram_restore_ms(1500);
        const int shed0 = log_count("memory: over the OS's budget for"), restored0 = log_count("RESTORED:");
        mv::vram_test(9900 * kMB, 10000 * kMB);  // 99%: past the 85% guard (blocks new things only): stays on
        frames(2.5);
        const bool notYet = mv::focus_ready();
        mv::vram_test(10100 * kMB, 10000 * kMB);  // over the budget itself
        frames(0.8);
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        frames(0.3);
        const int shedLines = log_count("memory: over the OS's budget for") - shed0;
        const int overWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        const bool kept = mv::focus_ready() && mv::count(mv::kDoubledDraws) > d0 && overWrong == 0 &&
                          wrong_eyes() == 0 && shedLines == 1;
        mv::vram_test(9500 * kMB, 10000 * kMB);  // 95%: under the lower mark (97%)
        frames(2.0);
        const bool restored = log_count("RESTORED:") - restored0 == 1 && mv::focus_ready();
        mv::set_vram_guard(0);  // the control: over the budget with the guard off
        mv::vram_test(10100 * kMB, 10000 * kMB);
        frames(0.8);
        const int ctlLines = log_count("memory: over the OS's budget for") - shed0 - shedLines;
        mv::set_vram_guard(85);
        mv::vram_test(0, 0);
        mv::vram_restore_ms(0);
        mv::vram_guard_reset();
        std::printf(
            "d3d12 multiview gate vram shed: on_at_99%%_for_2.5s=%d over_budget: shed_lines=%d focus_kept=%d "
            "focus_wrong=%d; restored=%d debug_errors=%d -> %s\n",
            notYet ? 1 : 0, shedLines, kept ? 1 : 0, overWrong, restored ? 1 : 0, errors("vram shed"),
            notYet && kept && restored ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf("     log: %s\n", log_last("memory: over the OS's budget for").c_str());
        std::printf("d3d12 multiview gate vram shed control: the guard 0 over the budget, shed lines=%d -> %s\n",
                    ctlLines, ctlLines == 0 ? "FAIL as it must (nothing shed)" : "CHECK (shed with the guard off)");
        check(notYet && kept && restored && ctlLines == 0,
              "vram guard: in the service, 99% of the budget stays on; over the budget sheds with the focus views "
              "kept (slice 1 right, the eyes right); restored under the lower mark; the guard 0 sheds nothing");
    }
    // The focus image past the guard (session-20261221-160023: a live focus size change at 12185 of 13001 MB, the guard
    // 85%: the new image refused each frame, the area frozen at the old box, still so back at the old size). The image
    // and its copy are the focus views' own: at 95% the first image, a size change live, the size back, and the same
    // while shedding and with ace_multiview_vram_guard_rooms=1 are all composed at their box; the optional kinds stay
    // refused. A creation that fails keeps the old image (the size back shows at once), is asked again every 30 frames
    // (not each frame), said once. Control: the old rule (the image optional) has no image after the size change.
    {
        constexpr uint64_t kMB = 1ull << 20;
        mv::Geometry g2 = g;
        g2.box = 0.25;
        mv::Geometry used2 = g2;
        used2.eyeW = used2.eyeH = kEye;
        mv::focus_size(used2, 1.0, 0);
        // Frames of `gg` until the image answers at its size and box: the frames it took (0: not within `tries`).
        auto shown = [&](const mv::Geometry& gg, const mv::Geometry& size, int tries) {
            for (int i = 0; i < tries; ++i) {
                mv::frame_from(gg, 1.0, 0);
                record(true);
                ID3D12Resource* img = nullptr;
                D3D12_RESOURCE_STATES st{};
                mv::Geometry drawn;
                if (mv::debug_image(img, st) && img && img->GetDesc().Width == 2 * size.focusW &&
                    img->GetDesc().Height == size.focusH && mv::debug_geometry(drawn) && drawn.box == gg.box)
                    return i + 1;
            }
            return 0;
        };
        auto overFor = [&](double seconds) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
            while (std::chrono::steady_clock::now() < until) {
                mv::frame_from(g, 1.0, 0);
                record(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        };
        mv::vram_guard_reset();
        mv::vram_test(9500 * kMB, 10000 * kMB);  // 95%: past the 85% guard, under the budget
        const uint64_t past0 = mv::vram_past(), refused0 = mv::vram_refused();
        const int remade0 = log_count("made for the new focus size");
        mv::focus_image_release();
        const int first = shown(g, used, 3), bigger = shown(g2, used2, 3), back = shown(g, used, 3);
        const int remadeLines = log_count("made for the new focus size") - remade0;
        const bool remadePast =
            log_last("made for the new focus size").find("past the guard: yes") != std::string::npos;
        int optRefused = 0, imageMade = 0;
        mv::vram_kinds(optRefused, imageMade);
        const uint64_t refusedPast = mv::vram_refused() - refused0;
        const bool pastOk = first && bigger && back && mv::vram_past() > past0 && refusedPast == 0 &&
                            remadeLines == 2 && remadePast && optRefused == 3 && imageMade == 2;
        // Over the OS's budget a while (shedding): the same.
        mv::vram_restore_ms(60000);
        mv::vram_test(10100 * kMB, 10000 * kMB);
        overFor(0.8);
        const bool shedding = mv::vram_shedding();
        const int shedBigger = shown(g2, used2, 3), shedBack = shown(g, used, 3);
        int shedOptRefused = 0, shedImageMade = 0;
        mv::vram_kinds(shedOptRefused, shedImageMade);
        mv::vram_test(9500 * kMB, 10000 * kMB);
        mv::vram_guard_reset();
        mv::vram_restore_ms(0);
        const bool shedOk = shedding && shedBigger && shedBack && shedOptRefused == 3 && shedImageMade == 2;
        // ace_multiview_vram_guard_rooms=1: rooms as before, the focus image made past it all the same.
        mv::set_vram_guard_rooms(true);
        const int roomsBigger = shown(g2, used2, 3), roomsBack = shown(g, used, 3);
        mv::set_vram_guard_rooms(false);
        const bool roomsOk = roomsBigger && roomsBack;
        // A creation that fails (a full heap): the eyes alone, asked again every 30 frames (2 failures in 40 frames,
        // not 40), said once; the size back shows the old image at once; the failure over, the new size made.
        const uint32_t failed0 = mv::focus_image_failures();
        const int failLines0 = log_count("not made (out of video memory"),
                  backLines0 = log_count("failure(s): the focus");
        mv::focus_image_fail_next(1000);
        const int failedShown = shown(g2, used2, 40);
        const uint32_t failedTimes = mv::focus_image_failures() - failed0;
        const int failBack = shown(g, used, 1);
        mv::focus_image_fail_next(0);
        const int afterFail = shown(g2, used2, 40), afterBack = shown(g, used, 3);
        const int failLines = log_count("not made (out of video memory") - failLines0;
        const int recoverLines = log_count("failure(s): the focus") - backLines0;
        const bool failOk = !failedShown && failedTimes >= 1 && failedTimes <= 2 && failBack == 1 && afterFail &&
                            afterBack && failLines == 1 && recoverLines == 1;
        // The control: the old rule, the image optional to the guard.
        mv::focus_image_old_rule(true);
        const int ctlBigger = shown(g2, used2, 40);
        mv::focus_image_old_rule(false);
        mv::vram_test(0, 0);
        const int restored = shown(g, used, 3);
        const bool ok = pastOk && shedOk && roomsOk && failOk && restored && errors("focus image past the guard") == 0;
        std::printf(
            "d3d12 multiview gate focus image guard: usage=9500MB budget=10000MB guard=85%% first=%d size_change=%d "
            "(%ux%u box %.2f) back=%d (%ux%u) remade_lines=%d past=%d refused=%llu optional_refused=%d of 3 "
            "image_kinds_made=%d of 2; shedding=%d change=%d back=%d optional_refused=%d; guard_rooms=1 change=%d "
            "back=%d; create fails: shown=%d failures=%u in 40 frames back_at_once=%d after=%d lines=%d+%d -> %s\n",
            first, bigger, 2 * used2.focusW, used2.focusH, g2.box, back, 2 * used.focusW, used.focusH, remadeLines,
            remadePast ? 1 : 0, static_cast<unsigned long long>(refusedPast), optRefused, imageMade, shedding ? 1 : 0,
            shedBigger, shedBack, shedOptRefused, roomsBigger, roomsBack, failedShown, failedTimes, failBack, afterFail,
            failLines, recoverLines, ok ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf("     log: %s\n", log_last("made for the new focus size").c_str());
        std::printf("     log: %s\n", log_last("not made (out of video memory").c_str());
        std::printf(
            "d3d12 multiview gate focus image guard control: the old rule (the focus image optional), size change at "
            "95%%: shown=%d -> %s\n",
            ctlBigger, !ctlBigger ? "FAIL as it must (no image of the new size)" : "CHECK (shown)");
        check(ok && !ctlBigger,
              "vram guard: the focus image is the focus views' own: made past the guard on a live size change, the "
              "size back, while shedding and with guard_rooms=1; a failed creation retried at a bounded rate, the old "
              "size shown at once; the old rule leaves the area without its new image");
    }

    // A biased twin's pipeline refused by D3D12 (forced): made again from the unbiased rewrite, the refusal remembered
    // beside the twin cache so the next pipeline of the same shaders goes straight to the unbiased twin. Control: the
    // retry off, the twin lost as before.
    {
        std::error_code rec;
        const auto clearRefused = [&] {
            std::vector<std::filesystem::path> gone;
            for (const auto& f : std::filesystem::directory_iterator(cache, rec))
                if (f.path().filename().wstring().find(L".refused.txt") != std::wstring::npos) gone.push_back(f.path());
            for (const auto& f : gone) std::filesystem::remove(f, rec);
            return gone.size();
        };
        const auto makeOne = [&](uint64_t& made, uint64_t& refused) {
            const uint64_t m0 = mv::count(mv::kTwinsMade), r0 = mv::count(mv::kTwinsRefused);
            ComPtr<ID3D12PipelineState> p;
            r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&p));
            const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (mv::count(mv::kTwinsMade) == m0 && mv::count(mv::kTwinsRefused) == r0 &&
                   std::chrono::steady_clock::now() < by)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            made = mv::count(mv::kTwinsMade) - m0;
            refused = mv::count(mv::kTwinsRefused) - r0;
        };
        clearRefused();
        const mv::TwinShaders biasedPs = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache, false, false, false, true);
        mv::set_periphery_mip_twins(true);
        mv::twin_bias_refusal_for_tests(true, true);
        const mv::PeripheryMipCounts c0 = mv::periphery_mip_counts();
        uint64_t m1 = 0, r1 = 0, m2 = 0, r2 = 0, m3 = 0, r3 = 0;
        makeOne(m1, r1);
        const mv::PeripheryMipCounts c1 = mv::periphery_mip_counts();
        const std::string retryLine = log_last("biased pipeline refused by D3D12");
        makeOne(m2, r2);  // (remembered: no biased attempt)
        const mv::PeripheryMipCounts c2 = mv::periphery_mip_counts();
        const std::string skipLine = log_last("D3D12 refused its biased pipeline before");
        const size_t remembered = clearRefused();
        mv::twin_bias_refusal_for_tests(true, false);
        makeOne(m3, r3);
        const mv::PeripheryMipCounts c3 = mv::periphery_mip_counts();
        mv::twin_bias_refusal_for_tests(false, true);
        mv::set_periphery_mip_twins(false);
        clearRefused();
        const bool ok = biasedPs.biased && m1 == 1 && r1 == 0 && c1.retried > c0.retried &&
                        c1.retryFailed == c0.retryFailed && remembered >= 1 && m2 == 1 && r2 == 0 &&
                        c2.skipped > c1.skipped && c2.retried == c1.retried;
        std::printf(
            "d3d12 multiview gate biased twin refused: biased_ps=%d; refused then: twin made=%llu refused=%llu "
            "retried=%llu; next pipeline: made=%llu skipped=%llu (no biased attempt), remembered files=%zu -> %s\n",
            biasedPs.biased, static_cast<unsigned long long>(m1), static_cast<unsigned long long>(r1),
            static_cast<unsigned long long>(c1.retried - c0.retried), static_cast<unsigned long long>(m2),
            static_cast<unsigned long long>(c2.skipped - c1.skipped), remembered, ok ? "PASS" : "CHECK");
        std::printf("     log: %s\n     log: %s\n", retryLine.c_str(), skipLine.c_str());
        const bool lost = m3 == 0 && r3 == 1 && c3.retried == c2.retried;
        std::printf("d3d12 multiview gate biased twin refused control: no retry, twin made=%llu refused=%llu -> %s\n",
                    static_cast<unsigned long long>(m3), static_cast<unsigned long long>(r3),
                    lost ? "FAIL as it must (the twin lost)" : "CHECK (the control made a twin)");
        check(ok && lost,
              "twin bias: a refused biased pipeline gives the plain twin, remembered; without the retry none");
    }

