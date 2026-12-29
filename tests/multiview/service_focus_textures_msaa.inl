// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus textures under the game's MSAA ([experiment] ace_multiview_focus_textures_msaa, on unless 0): a focus
// past the eye's size with 2- and 4-sample rooms draws into multisampled focus textures of the rooms' sample count.
// The focus pixels against the expected focus views (resolved: only edge pixels may blend), the debug image (the box
// resolve of the set) against our own resolve of the set, a size change, drop-first, two room generations alive at a
// sample-count switch; the off switch the control (slice 1 at its capped size, as before). (recon: ace/multiview-msaa)
{
    const float msClear[4] = {-1, -1, -1, -1};
    struct MsRooms {
        UINT samples = 0;
        ComPtr<ID3D12Resource> colour, depth;
        ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
        ComPtr<ID3D12PipelineState> pso;
    };
    auto msRooms = [&](UINT samples) {
        MsRooms m;
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qc{DXGI_FORMAT_R32G32B32A32_FLOAT, samples};
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qd{DXGI_FORMAT_D32_FLOAT, samples};
        if (FAILED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qc, sizeof(qc))) ||
            !qc.NumQualityLevels ||
            FAILED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qd, sizeof(qd))) ||
            !qd.NumQualityLevels)
            return m;
        m.samples = samples;
        D3D12_RESOURCE_DESC md = colour->GetDesc();
        md.SampleDesc = {samples, 0};
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&m.colour));
        md.Format = DXGI_FORMAT_D32_FLOAT;
        md.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                          IID_PPV_ARGS(&m.depth));
        D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        r.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&m.rtvHeap));
        h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        r.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&m.dsvHeap));
        D3D12_RENDER_TARGET_VIEW_DESC rv1{};
        rv1.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rv1.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        r.device->CreateRenderTargetView(m.colour.Get(), &rv1, m.rtvHeap->GetCPUDescriptorHandleForHeapStart());
        D3D12_DEPTH_STENCIL_VIEW_DESC dv1{};
        dv1.Format = DXGI_FORMAT_D32_FLOAT;
        dv1.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        r.device->CreateDepthStencilView(m.depth.Get(), &dv1, m.dsvHeap->GetCPUDescriptorHandleForHeapStart());
        D3D12_GRAPHICS_PIPELINE_STATE_DESC mp = pd;
        mp.SampleDesc = {samples, 0};
        const uint64_t t0 = mv::count(mv::kTwinsMade);
        r.device->CreateGraphicsPipelineState(&mp, IID_PPV_ARGS(&m.pso));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsMade) == t0 && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return m;
    };
    // One stereo pass (doubled, one call) into a set of multisampled rooms, submitted.
    auto msPass = [&](const MsRooms& m) {
        const D3D12_CPU_DESCRIPTOR_HANDLE mr = m.rtvHeap->GetCPUDescriptorHandleForHeapStart(),
                                          md = m.dsvHeap->GetCPUDescriptorHandleForHeapStart();
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), m.pso.Get());
        r.list->OMSetRenderTargets(1, &mr, FALSE, &md);
        r.list->ClearRenderTargetView(mr, msClear, 0, nullptr);
        r.list->ClearDepthStencilView(md, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        r.list->SetGraphicsRootSignature(root.Get());
        const float shift[4] = {};
        r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
        D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                               {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        r.list->RSSetScissorRects(2, sc);
        r.list->RSSetViewports(2, v);
        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
        r.list->IASetVertexBuffers(0, 1, &vbv);
        r.list->DrawInstanced(4, 2, 0, 0);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {m.colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // A multisampled focus texture (at rest in COMMON) resolved by us, outside the hooks, and read.
    // (`sub`/`state`: a room's slice 1 in its own state, for the capped picture of the controls)
    auto msTexPx = [&](ID3D12Resource* t, UINT& w, UINT& h, UINT sub = 0,
                       D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON) {
        const D3D12_RESOURCE_DESC td1 = t->GetDesc();
        ComPtr<ID3D12Resource> plain1;
        {
            const mv::OwnScope own;
            D3D12_RESOURCE_DESC d1 = td1;
            d1.SampleDesc = {1, 0};
            d1.Alignment = 0;  // (a multisampled texture's 4 MB alignment isn't a single-sample one's)
            d1.Flags = D3D12_RESOURCE_FLAG_NONE;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d1, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                                              nullptr, IID_PPV_ARGS(&plain1));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {t, sub, state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
            r.list->ResourceBarrier(1, &b);
            r.list->ResolveSubresource(plain1.Get(), 0, t, sub, DXGI_FORMAT_R32G32B32A32_FLOAT);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        const std::vector<uint8_t> bytes = read_sub0(r, plain1.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, 16, w, h);
        std::vector<float> f(bytes.size() / 4);
        std::memcpy(f.data(), bytes.data(), bytes.size());
        return f;
    };
    // Wrong focus pixels away from the square's edges (an edge pixel's samples may blend with the clear),
    // and the lit ones: against the focus views computed directly at the set's size.
    auto msWrong = [&](const std::vector<float>& px, UINT w, UINT h, const mv::Geometry& fg, int& lit) {
        lit = 0;
        if (px.size() < size_t(w) * h * 4) return -1;
        auto inside = [&](int x, int y) {
            const int e = x < int(fg.focusW) ? 0 : x < int(2 * fg.focusW) ? 1 : -1;
            if (e < 0 || y < 0 || y >= int(fg.focusH) || x < 0) return false;
            const double fx = (x - e * int(fg.focusW) + 0.5) / fg.focusW * 2 - 1, fy = 1 - (y + 0.5) / fg.focusH * 2;
            const double nx = fg.centre[e][0] + fg.box * fx, ny = fg.centre[e][1] + fg.box * fy;
            return nx > -0.5 && nx < 0 && ny > -0.5 && ny < 0;
        };
        int wrong = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const bool in = inside(int(x), int(y));
                const bool edge = in != inside(int(x) - 1, int(y)) || in != inside(int(x) + 1, int(y)) ||
                                  in != inside(int(x), int(y) - 1) || in != inside(int(x), int(y) + 1);
                const float* c = &px[(size_t(y) * w + x) * 4];
                lit += in ? 1 : 0;
                if (edge) continue;
                const int e = x < fg.focusW ? 0 : 1;
                const double fx = (x - e * fg.focusW + 0.5) / fg.focusW * 2 - 1, fy = 1 - (y + 0.5) / fg.focusH * 2;
                const double nx = fg.centre[e][0] + fg.box * fx, ny = fg.centre[e][1] + fg.box * fy;
                const bool ok = in ? close_to(c[0], e * kEye + (nx + 1) * kEye / 2, 1e-2) &&
                                         close_to(c[1], (1 - ny) * kEye / 2, 1e-2)
                                   : c[0] == -1.0f;
                wrong += ok ? 0 : 1;
            }
        return wrong;
    };
    auto msGeometry = [&](double density, uint32_t w, uint32_t h) {
        mv::Geometry x = g;
        x.eyeW = x.eyeH = kEye;
        mv::focus_size(x, density, 0);
        if (w) x.focusW = w, x.focusH = h, x.capped = false;
        return x;
    };
    // A focus past the eye at `density`: the set's texture of `m` checked (its samples, its pixels).
    struct MsCheck {
        bool made = false;
        UINT samples = 0;
        uint32_t w = 0, h = 0;
        int wrong = -1, lit = 0;
    };
    auto msCheck = [&](const MsRooms& m, double density) {
        MsCheck c;
        for (int i = 0; i < 2; ++i) {  // (a frame to take the set, a frame drawn with it)
            mv::frame_from(g, density, 0);
            msPass(m);
        }
        ComPtr<ID3D12Resource> t = mv::focus_texture_of(m.colour.Get());
        mv::focus_textures_size(c.w, c.h);
        c.made = t != nullptr;
        if (!t) return c;
        c.samples = t->GetDesc().SampleDesc.Count;
        UINT w = 0, h = 0;
        const std::vector<float> px = msTexPx(t.Get(), w, h);
        c.wrong = msWrong(px, w, h, msGeometry(density, c.w, c.h), c.lit);
        return c;
    };
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::set_focus_textures_msaa(true);
    const int msLogAt = log_print("focus textures:", 1 << 30);
    // (the debug layer's errors printed as they come: one that breaks names itself before the break)
    ComPtr<ID3D12InfoQueue1> iq1;
    DWORD iqCookie = 0;
    if (iq && SUCCEEDED(iq.As(&iq1)))
        iq1->RegisterMessageCallback(
            [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR text, void*) {
                if (sev <= D3D12_MESSAGE_SEVERITY_ERROR) std::printf("     debug layer now: %d: %s\n", id, text);
            },
            D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &iqCookie);
    std::puts("note focus textures under MSAA: rooms");
    // One generation (2x) first; the 4x one made only after its set exists (the game makes the new before it lets the
    // old go), then the 2x let go.
    MsRooms two = msRooms(2), four;
    bool allOk = true;
    auto sizes = [&](const MsRooms& m) {
        const MsCheck a = msCheck(m, 3.0);
        const MsCheck b = msCheck(m, 3.5);  // (a live size change)
        const ComPtr<ID3D12Resource> dt = mv::focus_texture_of(m.depth.Get());
        const UINT depthSamples = dt ? dt->GetDesc().SampleDesc.Count : 0;
        const int msErr = errors("focus textures under MSAA");
        const bool setOk = a.made && a.samples == m.samples && a.w == 96 && a.wrong == 0 && a.lit > 0 && b.made &&
                           b.samples == m.samples && b.w == 112 && b.wrong == 0 && b.lit > 0 &&
                           depthSamples == m.samples && msErr == 0;
        allOk = allOk && setOk;
        std::printf(
            "d3d12 multiview gate focus-textures msaa: %ux: 96: made=%d samples=%u wrong=%d (lit %d); 112: "
            "made=%d samples=%u wrong=%d (lit %d); depth samples=%u; errors=%d -> %s\n",
            m.samples, a.made ? 1 : 0, a.samples, a.wrong, a.lit, b.made ? 1 : 0, b.samples, b.wrong, b.lit,
            depthSamples, msErr, setOk ? "PASS" : "CHECK");
        check(setOk, "focus textures under MSAA: made at the rooms' sample count, the focus views drawn there");
    };
    if (two.samples) sizes(two);
    // The sample-count switch with video memory short: the 2x set in use, the 4x rooms made (two generations alive):
    // the set in use let go first (drop-first), the new one made with each room's texture at its own count; then the
    // 2x rooms released and the 4x kept.
    if (two.samples) {
        msCheck(two, 3.0);
        mv::focus_textures_memory_for_tests(1, false);
        four = msRooms(4);
        bool dropHeld = false;
        int waited = 0;
        if (four.samples) {
            mv::frame_from(g, 3.0, 0);
            msPass(four);
            dropHeld = mv::focus_textures_drop_waiting();
            while (!mv::focus_texture_of(four.colour.Get()) && waited < 80) {
                mv::frame_from(g, 3.0, 0);
                msPass(four);
                ++waited;
            }
        }
        mv::focus_textures_memory_for_tests(0, false);
        ComPtr<ID3D12Resource> t2 = mv::focus_texture_of(two.colour.Get()),
                               t4 = four.samples ? mv::focus_texture_of(four.colour.Get()) : nullptr;
        const bool both = t2 && t4 && t2->GetDesc().SampleDesc.Count == 2 && t4->GetDesc().SampleDesc.Count == 4;
        const bool said = !log_last_here("memory short at a sample-count change (2 -> 4 sample(s))").empty();
        t2.Reset(), t4.Reset();
        two = MsRooms{};  // (the old generation released)
        const MsCheck kept = four.samples ? msCheck(four, 3.0) : MsCheck{};
        const bool switchOk =
            !four.samples || (dropHeld && said && both && kept.made && kept.samples == 4 && kept.wrong == 0 &&
                              errors("focus textures under MSAA: a sample-count switch") == 0);
        std::printf(
            "d3d12 multiview gate focus-textures msaa switch: memory short at 2x -> 4x: drop-first held=%d said=%d, "
            "made after %d frame(s); two generations alive, each at its count=%d; the old let go: the new kept, "
            "samples=%u wrong=%d -> %s\n",
            dropHeld ? 1 : 0, said ? 1 : 0, waited, both ? 1 : 0, kept.samples, kept.wrong,
            switchOk ? "PASS" : "CHECK");
        check(switchOk, "focus textures under MSAA: a sample-count switch, memory short, two room generations alive");
        std::printf("     log: %s\n     log: %s\n", log_last_here("memory short: size change").c_str(),
                    log_last_here("still held after").c_str());
    }
    if (!four.samples) four = msRooms(4);
    if (four.samples) sizes(four);
    // The debug image (the set's box resolve, tonemapped) against the focus views computed directly (edges left
    // out: their samples blend).
    if (four.samples) {
        std::puts("note focus textures under MSAA: the debug image");
        const MsCheck dbgAt = msCheck(four, 3.0);
        ID3D12Resource* dbgImage = nullptr;
        D3D12_RESOURCE_STATES dbgState{};
        const bool answered = mv::debug_image(dbgImage, dbgState) && dbgImage;
        int dbgDiffer = -1, lit = 0;
        if (answered) {
            UINT iw = 0, ih = 0;
            const std::vector<uint8_t> shown = read_sub0(r, dbgImage, dbgState, 4, iw, ih);
            const mv::Geometry fg = msGeometry(3.0, dbgAt.w, dbgAt.h);
            auto tone = [](double v) { return std::sqrt(std::max(v, 0.0) / (1 + std::max(v, 0.0))); };
            auto expect = [&](int x, int y, double& v) {  // (the red channel the focus view shows there; false: out)
                const int e = x < int(fg.focusW) ? 0 : x < int(2 * fg.focusW) ? 1 : -1;
                if (e < 0 || y < 0 || y >= int(fg.focusH) || x < 0) return false;
                const double fx = (x - e * int(fg.focusW) + 0.5) / fg.focusW * 2 - 1,
                             fy = 1 - (y + 0.5) / fg.focusH * 2;
                const double nx = fg.centre[e][0] + fg.box * fx, ny = fg.centre[e][1] + fg.box * fy;
                v = e * kEye + (nx + 1) * kEye / 2;
                return nx > -0.5 && nx < 0 && ny > -0.5 && ny < 0;
            };
            dbgDiffer = 0;
            for (UINT y = 0; y < std::min(ih, fg.focusH); ++y)
                for (UINT x = 0; x < std::min(iw, 2 * fg.focusW); ++x) {
                    double v = 0, n = 0;
                    const bool in = expect(int(x), int(y), v);
                    const bool edge = in != expect(int(x) - 1, int(y), n) || in != expect(int(x) + 1, int(y), n) ||
                                      in != expect(int(x), int(y) - 1, n) || in != expect(int(x), int(y) + 1, n);
                    if (edge) continue;
                    lit += in ? 1 : 0;
                    dbgDiffer +=
                        close_to(shown[(size_t(y) * iw + x) * 4] / 255.0, in ? tone(v) : 0.0, 1.5 / 255) ? 0 : 1;
                }
        }
        const bool resolveOk = answered && dbgDiffer == 0 && lit > 0;
        std::printf(
            "d3d12 multiview gate focus-textures msaa resolve: the debug image answered=%d, differs from the focus "
            "views computed directly %d (%d lit, edges left out) -> %s\n",
            answered ? 1 : 0, dbgDiffer, lit, resolveOk ? "PASS" : "CHECK");
        check(resolveOk, "focus textures under MSAA: the box resolve of the set shows the focus views");
    }
    // Drop-first (video memory short at a size change): the old set let go, the new one made after.
    if (four.samples) {
        msCheck(four, 3.0);
        mv::focus_textures_memory_for_tests(1, false);
        int waited = 0;
        mv::frame_from(g, 3.5, 0);
        msPass(four);
        const bool dropHeld = mv::focus_textures_drop_waiting();
        while (!mv::focus_texture_of(four.colour.Get()) && waited < 80) {
            mv::frame_from(g, 3.5, 0);
            msPass(four);
            ++waited;
        }
        const MsCheck after = msCheck(four, 3.5);
        mv::focus_textures_memory_for_tests(0, false);
        const bool dropOk = dropHeld && after.made && after.samples == 4 && after.w == 112 && after.wrong == 0 &&
                            errors("focus textures under MSAA: drop-first") == 0;
        std::printf(
            "d3d12 multiview gate focus-textures msaa drop-first: held=%d, made after %d frame(s), samples=%u "
            "wrong=%d -> %s\n",
            dropHeld ? 1 : 0, waited, after.samples, after.wrong, dropOk ? "PASS" : "CHECK");
        check(dropOk, "focus textures under MSAA: memory short, the old set let go first, the new one made");
    }
    // 8 samples: as 2 and 4 (ACE's MSAA 8x).
    {
        MsRooms eight = msRooms(8);
        if (eight.samples)
            sizes(eight);
        else
            std::puts("note 8x MSAA of RGBA32F / D32 not offered here: the 8x sizes skipped");
    }
    // A live change of the game's MSAA, 8 -> 4 -> 2 -> 1 -> 8, frames in flight across each switch: the new rooms'
    // frames submitted while the old rooms' last frames still run (three lists of their own, no wait between), the
    // old generation let go once the queue is idle (as a game does). Each step's set made at its count, the debug
    // layer silent, the last set's focus pixels right.
    {
        ComPtr<ID3D12CommandAllocator> ca[3];
        ComPtr<ID3D12GraphicsCommandList> cl[3];
        for (int i = 0; i < 3; ++i) {
            r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca[i]));
            if (ca[i])
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca[i].Get(), nullptr,
                                            IID_PPV_ARGS(&cl[i]));
            if (cl[i]) cl[i]->Close();
        }
        // (one frame on list i, not waited for: msPass's recording)
        auto passOn = [&](const MsRooms& m, int i) {
            const D3D12_CPU_DESCRIPTOR_HANDLE mr = m.rtvHeap->GetCPUDescriptorHandleForHeapStart(),
                                              md = m.dsvHeap->GetCPUDescriptorHandleForHeapStart();
            ID3D12GraphicsCommandList* l = cl[i].Get();
            ca[i]->Reset();
            l->Reset(ca[i].Get(), m.pso.Get());
            l->OMSetRenderTargets(1, &mr, FALSE, &md);
            l->ClearRenderTargetView(mr, msClear, 0, nullptr);
            l->ClearDepthStencilView(md, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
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
            l->DrawInstanced(4, 2, 0, 0);
            l->Close();
            ID3D12CommandList* ls[] = {l};
            r.queue->ExecuteCommandLists(1, ls);
        };
        // (1 sample: the rooms single-sample, their views 2D)
        auto oneRooms = [&]() {
            MsRooms m;
            m.samples = 1;
            D3D12_RESOURCE_DESC md = colour->GetDesc();
            md.SampleDesc = {1, 0};
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&m.colour));
            md.Format = DXGI_FORMAT_D32_FLOAT;
            md.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                              IID_PPV_ARGS(&m.depth));
            D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&m.rtvHeap));
            h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            r.device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&m.dsvHeap));
            D3D12_RENDER_TARGET_VIEW_DESC rv1{};
            rv1.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            rv1.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            r.device->CreateRenderTargetView(m.colour.Get(), &rv1, m.rtvHeap->GetCPUDescriptorHandleForHeapStart());
            D3D12_DEPTH_STENCIL_VIEW_DESC dv1{};
            dv1.Format = DXGI_FORMAT_D32_FLOAT;
            dv1.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            r.device->CreateDepthStencilView(m.depth.Get(), &dv1, m.dsvHeap->GetCPUDescriptorHandleForHeapStart());
            D3D12_GRAPHICS_PIPELINE_STATE_DESC mp = pd;
            mp.SampleDesc = {1, 0};
            const uint64_t t0 = mv::count(mv::kTwinsMade);
            r.device->CreateGraphicsPipelineState(&mp, IID_PPV_ARGS(&m.pso));
            const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (mv::count(mv::kTwinsMade) == t0 && std::chrono::steady_clock::now() < by)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return m;
        };
        const bool listsMade = cl[0] && cl[1] && cl[2];
        const UINT chain[] = {8, 4, 2, 1, 8};
        MsRooms old;
        std::string steps;
        bool chainOk = listsMade;
        int stepsRun = 0;
        for (const UINT n : chain) {
            MsRooms m = n == 1 ? oneRooms() : msRooms(n);
            if (!m.samples || !m.colour || !m.depth || !m.pso) {
                steps += " " + std::to_string(n) + "x:not offered";
                continue;
            }
            for (int f = 0; f < 3 && listsMade; ++f) {  // (the switch's frames, the old rooms' still in flight)
                mv::frame_from(g, 3.0, 0);
                passOn(m, f);
            }
            r.wait();
            old = MsRooms{};  // (the old generation let go, the queue idle)
            ComPtr<ID3D12Resource> stepTex = mv::focus_texture_of(m.colour.Get());
            const UINT got = stepTex ? stepTex->GetDesc().SampleDesc.Count : 0;
            const int stepErrors = errors("focus textures under MSAA: a live change with frames in flight");
            steps += " " + std::to_string(n) + "x:set " + std::to_string(got) + " errors " + std::to_string(stepErrors);
            chainOk = chainOk && got == n && stepErrors == 0;
            ++stepsRun;
            old = std::move(m);
        }
        const MsCheck last = old.samples > 1 ? msCheck(old, 3.0) : MsCheck{};
        chainOk = chainOk && stepsRun >= 4 && (old.samples < 2 || (last.made && last.wrong == 0));
        std::printf(
            "d3d12 multiview gate focus-textures msaa live change: 8 -> 4 -> 2 -> 1 -> 8 with frames in flight:%s; the "
            "last set's pixels wrong=%d -> %s\n",
            steps.c_str(), last.wrong, chainOk ? "PASS" : "CHECK");
        check(chainOk, "focus textures under MSAA: a live change of the sample count, frames in flight, no error");
        old = MsRooms{};
        mv::frame_from(g, 3.0, 0);
    }
    // Control: the off switch (the rule before): no focus textures with multisampled rooms, slice 1 capped; and that
    // capped picture through the same pixel check fails it.
    if (four.samples) {
        mv::set_focus_textures_msaa(false);
        const MsCheck off = msCheck(four, 3.0);
        UINT cw = 0, ch = 0;
        int cLit = 0;
        const std::vector<float> capped = msTexPx(four.colour.Get(), cw, ch, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const int cappedWrong = msWrong(capped, cw, ch, msGeometry(3.0, 96, 96), cLit);
        std::printf(
            "d3d12 multiview gate focus-textures msaa control: ace_multiview_focus_textures_msaa=0, made=%d; the "
            "capped "
            "slice-1 picture (%ux%u) through the focus check: wrong=%d -> %s\n",
            off.made ? 1 : 0, cw, ch, cappedWrong, !off.made && cappedWrong != 0 ? "FAIL as it must" : "CHECK");
        check(!off.made && cappedWrong != 0,
              "focus textures under MSAA control: the off switch keeps slice 1 capped, and the check sees it");
        mv::set_focus_textures_msaa(true);
    }
    if (!allOk) log_print("focus textures:", msLogAt);
    if (iq1 && iqCookie) iq1->UnregisterMessageCallback(iqCookie);
    two = MsRooms{};
    four = MsRooms{};
    mv::frame_from(g, 1.0, 0);
    mv::set_focus_textures(false);
    mv::focus_textures_settle_ms(500);
    mv::frame_from(g, 1.0, 0);
}
