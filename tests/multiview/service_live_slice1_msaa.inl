// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Live eyes in slice-1 mode under the game's MSAA (ace_multiview_live_slice1_msaa, on unless 0): the culling
// stages' split draws (ExecuteIndirects and a direct draw, never one doubled call) into 2- and 4-sample rooms, the eyes
// live at two shares. Slice 0 (resolved) against a reference the game draws itself at the region's size (its own
// viewports and scissors scaled, live periphery off), slice 1 against the launch size's; the off switch the control.
// (recon: ace/multiview-msaa)
for (const UINT samples : {2u, 4u}) {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qc{DXGI_FORMAT_R32G32B32A32_FLOAT, samples};
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qdepth{DXGI_FORMAT_D32_FLOAT, samples};
    if (FAILED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qc, sizeof(qc))) ||
        !qc.NumQualityLevels ||
        FAILED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qdepth, sizeof(qdepth))) ||
        !qdepth.NumQualityLevels) {
        std::printf("note %ux MSAA of RGBA32F / D32 not offered here: live slice 1 under MSAA skipped\n", samples);
        continue;
    }
    // The game's multisampled atlas colour and depth (rooms) and its split pipeline at that sample count.
    D3D12_RESOURCE_DESC md = colour->GetDesc();
    md.SampleDesc = {samples, 0};
    ComPtr<ID3D12Resource> msColour, msDepth;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&msColour));
    md.Format = DXGI_FORMAT_D32_FLOAT;
    md.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                      IID_PPV_ARGS(&msDepth));
    ComPtr<ID3D12DescriptorHeap> msRtvHeap, msDsvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC mh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&mh, IID_PPV_ARGS(&msRtvHeap));
    mh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    r.device->CreateDescriptorHeap(&mh, IID_PPV_ARGS(&msDsvHeap));
    const D3D12_CPU_DESCRIPTOR_HANDLE mrtv = msRtvHeap->GetCPUDescriptorHandleForHeapStart(),
                                      mdsv = msDsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC mrv{};
    mrv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    mrv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    r.device->CreateRenderTargetView(msColour.Get(), &mrv, mrtv);
    D3D12_DEPTH_STENCIL_VIEW_DESC mdv{};
    mdv.Format = DXGI_FORMAT_D32_FLOAT;
    mdv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    r.device->CreateDepthStencilView(msDepth.Get(), &mdv, mdsv);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC mpd = opd;
    mpd.SampleDesc = {samples, 0};
    const uint64_t msTwins0 = mv::count(mv::kTwinsMade), msFlags0 = mv::focus_cull_counts().flagTwins;
    ComPtr<ID3D12PipelineState> msPso;
    r.device->CreateGraphicsPipelineState(&mpd, IID_PPV_ARGS(&msPso));
    const auto msBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((mv::count(mv::kTwinsMade) == msTwins0 || mv::focus_cull_counts().flagTwins == msFlags0) &&
           std::chrono::steady_clock::now() < msBy)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    // One frame's draws into the multisampled rooms, as drawsInto: `share` < 1 the game's own viewports
    // and scissors at the region's size (the reference), 1 the launch size's (the service scales them).
    auto msDraws = [&](double share) {
        const mv::LiveEyes le = mv::live_eye_size(kEye, kEye, share, share);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), msPso.Get());
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {instances.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
        r.list->ResourceBarrier(1, &b);
        const float clear[4] = {-1, -1, -1, -1};
        r.list->OMSetRenderTargets(1, &mrtv, FALSE, &mdsv);
        r.list->ClearRenderTargetView(mrtv, clear, 0, nullptr);
        r.list->ClearDepthStencilView(mdsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        r.list->SetGraphicsRootSignature(objRoot.Get());
        r.list->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
        D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                               {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        for (int i = 0; i < 2; ++i) v[i] = mv::live_viewport(le, v[i]), sc[i] = mv::live_rect(le, sc[i]);
        r.list->RSSetScissorRects(2, sc);
        r.list->RSSetViewports(2, v);
        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{quadVb->GetGPUVirtualAddress(), sizeof(quad), 8},
                                                  {instances->GetGPUVirtualAddress(), 1024, 8}};
        r.list->IASetVertexBuffers(0, 2, vbvs);
        const D3D12_INDEX_BUFFER_VIEW ibv{quadIb->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
        r.list->IASetIndexBuffer(&ibv);
        for (UINT c = 0; c < 4; ++c) r.list->ExecuteIndirect(osig.Get(), 1, commands.Get(), c * 32, nullptr, 0);
        r.list->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
        r.list->DrawIndexedInstanced(6, 2, 0, 0, 20);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // A slice of the multisampled colour resolved by us (not the game's call: no hook sees it) and read.
    ComPtr<ID3D12Resource> plainCopy;
    {
        const mv::OwnScope own;
        D3D12_RESOURCE_DESC pd1 = colour->GetDesc();
        pd1.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pd1, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
                                          IID_PPV_ARGS(&plainCopy));
    }
    auto msRead = [&](UINT slice) {
        {
            const mv::OwnScope own;
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {msColour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
            r.list->ResourceBarrier(1, &b);
            r.list->ResolveSubresource(plainCopy.Get(), 0, msColour.Get(), slice, DXGI_FORMAT_R32G32B32A32_FLOAT);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        return read_slice(r, plainCopy.Get(), 0, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    };
    // Three frames at a share in culling mode 2 (every stereo draw split): the last one's picture.
    // `gameShare`: the reference's own viewports (live periphery at the launch size then).
    auto msFrames = [&](double share, double gameShare, const char* what) {
        mv::set_eye_region(share, share);
        mv::set_focus_cull(2, 0, plain);
        for (int i = 0; i < 6; ++i) {
            visibility(false);
            msDraws(gameShare);
            mv::frame_from(g, 1.0, 0);
        }
        return Picture{msRead(0), msRead(1), errors(what)};
    };
    auto liveAt = [](uint32_t w) {
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW == w && st.liveW < st.launchW;
    };
    mv::LiveRule keepPsMsaa;  // (rules given: the stereo pixel shader reviewed, nothing to patch)
    keepPsMsaa.stage = mv::kLiveStagePs;
    keepPsMsaa.shader = mv::live_hash(ps.data(), ps.size());
    keepPsMsaa.rows = 1;
    keepPsMsaa.op = mv::kLiveKeep;
    mv::live_eyes_for_tests(true);
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    mv::set_live_constants({keepPsMsaa});
    mv::set_live_slice1(true);
    mv::set_live_slice1_msaa(true);
    const int msLogAt = log_print("d3d12 multiview: live eyes", 1 << 30);
    const Picture msLaunch = msFrames(1.0, 1.0, "msaa slice 1: the launch size");
    bool sharesOk = true;
    char line[512];
    for (const double share : {0.5, 0.75}) {
        const uint32_t lw = mv::live_eye_size(kEye, kEye, share, share).w;
        const Picture ref = msFrames(1.0, share, "msaa slice 1: the reference at the region's size");
        const Picture live = msFrames(share, 1.0, "msaa slice 1: live");
        const bool liveOn = liveAt(lw), set = mv::focus_texture_of(msColour.Get()) != nullptr;
        const int eyes = differ(ref.s0, live.s0), focusDiffers = differ(msLaunch.s1, live.s1);
        const bool rungOk = liveOn && !set && eyes == 0 && focusDiffers == 0 && drawn(live.s0) > 0 &&
                            drawn(live.s1) > 0 && live.errors == 0 && ref.errors == 0;
        sharesOk = sharesOk && rungOk;
        std::snprintf(line, sizeof(line),
                      "d3d12 multiview gate live-slice1 msaa: %ux, %.0f%% (eye %u px): live=%d, focus "
                      "textures made=%d; eyes differ from the reference drawn at the region's size %d, "
                      "slice 1 differs from the launch size's %d (drawn %d/%d px), debug errors=%d -> %s",
                      samples, share * 100, lw, liveOn ? 1 : 0, set ? 1 : 0, eyes, focusDiffers, drawn(live.s0),
                      drawn(live.s1), live.errors, rungOk ? "PASS" : "CHECK");
        std::puts(line);
        check(rungOk, "live slice 1 under MSAA: the eyes live into multisampled rooms, slice 1 as at launch");
    }
    // Control: the off switches (the rule before): multisampled rooms refuse slice-1 mode and take no focus
    // textures, so the launch size holds.
    mv::set_live_slice1_msaa(false);
    mv::set_focus_textures_msaa(false);
    const Picture heldPic = msFrames(0.5, 1.0, "msaa slice 1: the off switch");
    const bool heldLive = liveAt(mv::live_eye_size(kEye, kEye, 0.5, 0.5).w);
    const int heldEyes = differ(msLaunch.s0, heldPic.s0);
    std::printf(
        "d3d12 multiview gate live-slice1 msaa control: %ux, ace_multiview_live_slice1_msaa=0 and "
        "ace_multiview_focus_textures_msaa=0: live=%d, "
        "eyes differ from the launch size %d -> %s\n",
        samples, heldLive ? 1 : 0, heldEyes, !heldLive && heldEyes == 0 ? "FAIL as it must" : "CHECK");
    check(!heldLive && heldEyes == 0, "live slice 1 under MSAA control: the off switch holds the launch size");
    mv::set_live_slice1_msaa(true);
    mv::set_focus_textures_msaa(true);
    if (!sharesOk) log_print("d3d12 multiview: live eyes", msLogAt);
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    msFrames(1.0, 1.0, "msaa slice 1: the launch size again");
    mv::set_focus_textures(false);
    mv::focus_textures_settle_ms(500);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}
std::puts("note live slice 1 under MSAA: done, the single-sample rooms' frames again");
picture(1, 2, plain, "msaa slice 1: done");  // (the single-sample rooms' frames again)
