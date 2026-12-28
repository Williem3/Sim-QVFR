// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. DLSS per focus view's later passes and controls, stage 2 per eye, lifetimes, the late record, the launch
// cost and the shader dump.
            // The pass after the upscaler does more than copy (the game's per-view output x 2 + 0.5 over the right eye,
            // read by its viewport's coordinates): made again on slice 1 reading our upscaled view in its place, so its
            // work applies to ours (2.0 where ours is 0.75).
            constexpr char kUvVs[] = R"(
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.uv = p;
    return o;
})";
            constexpr char kMorePs[] = R"(
Texture2D<float4> A : register(t0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return A.Load(int3(uv * float2(64, 64), 0)) * 2 + 0.5;
})";
            const auto uvs = dxil::compile_hlsl(kUvVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
            const auto mps = dxil::compile_hlsl(kMorePs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC fp2 = fp;
            fp2.VS = {uvs.data(), uvs.size()};
            fp2.PS = {mps.data(), mps.size()};
            ComPtr<ID3D12PipelineState> morePso;
            r.device->CreateGraphicsPipelineState(&fp2, IID_PPV_ARGS(&morePso));
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 410), cpuAt(stage.Get(), 6),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 411), cpuAt(stage.Get(), 2),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 412), cpuAt(stage.Get(), 2),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const uint64_t read0 = mv::count(mv::kHandsRead);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), morePso.Get());
            const int pendMore =
                mv::focus_hand_back(r.list.Get(), perView.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            r.list->SetDescriptorHeaps(1, hs);
            D3D12_RESOURCE_BARRIER mb[2] = {};
            mb[0].Transition = {perView.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            mb[1].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(2, mb);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            const D3D12_VIEWPORT rightVp{float(kEye), 0, float(kEye), float(kEye), 0, 1};
            const D3D12_RECT rightSc{LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)};
            r.list->RSSetViewports(1, &rightVp);
            r.list->RSSetScissorRects(1, &rightSc);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(410));
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            for (auto& x : mb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(2, mb);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const std::vector<float> m1 = read_slice(r, bTex.Get(), 1), m0 = read_slice(r, bTex.Get(), 0);
            int moreWrong = 0, moreEye = 0;
            for (UINT y = 0; y < fh; ++y)
                for (UINT x = 0; x < 2 * fw; ++x)
                    for (int c = 0; c < 4; ++c)
                        moreWrong += m1[(y * kAtlasW + x) * 4 + c] == (x >= fw ? 2.0f : -2.0f) ? 0 : 1;
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = kEye; x < kAtlasW; ++x)
                    moreEye +=
                        close_to(m0[(y * kAtlasW + x) * 4], a0[(y * kAtlasW + x - kEye) * 4] * 2 + 0.5, 1e-4) ? 0 : 1;
            const bool moreOk =
                pendMore == 2 && moreWrong == 0 && moreEye == 0 && mv::count(mv::kHandsRead) == read0 + 1;
            std::printf(
                "d3d12 multiview gate F1b dlss hand-back read by the next pass: pending=%d focus_wrong=%d "
                "eye_wrong=%d read=%llu -> %s\n",
                pendMore, moreWrong, moreEye, static_cast<unsigned long long>(mv::count(mv::kHandsRead) - read0),
                moreOk ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf(
                "d3d12 multiview gate F1b dlss hand-back read control: a whole-atlas pass, ours copied after it "
                "(its x 2 + 0.5 lost: 0.75 in the focus view, %d wrong) -> %s\n",
                passWrong, passWrong == 0 ? "FAIL as it must" : "CHECK");
            check(moreOk && errors("dlss hand-back read") == 0,
                  "dlss: the pass after the upscaler (x 2 + 0.5) made again on slice 1 reads our upscaled view in "
                  "place of the game's output: its work applies to ours");
            // A depth-stencil source (the room depth): its focus view copied out through the core's stage (D3D12
            // copies depth only whole), its state from the list's barriers, then carried from the list closed last
            // that moved it; a room texture no list ever moved: refused, never assumed.
            {
                record(true);  // (the focus views' depth in slice 1)
                ComPtr<ID3D12Resource> oursD, depthBack, oursBack, eTex;
                D3D12_RESOURCE_DESC dd2 = colour->GetDesc();
                dd2.Width = fw;
                dd2.Height = fh;
                dd2.Format = DXGI_FORMAT_R32_FLOAT;
                dd2.Flags = D3D12_RESOURCE_FLAG_NONE;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd2, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&oursD));
                D3D12_RESOURCE_DESC ed = colour->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ed, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&eTex));  // (a room texture never moved)
                D3D12_RESOURCE_DESC two = depth->GetDesc();
                two.DepthOrArraySize = 2;
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT dfp{};
                UINT64 depthBytes = 0;
                r.device->GetCopyableFootprints(&two, 1, 1, 0, &dfp, nullptr, nullptr, &depthBytes);
                const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                D3D12_RESOURCE_DESC rbd = bd;
                rbd.Width = depthBytes;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&depthBack));
                rbd.Width = 256 * kEye;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&oursBack));
                const uint64_t focusCopies0 = mv::count(mv::kFocusCopies);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER db{};
                db.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &db);
                mv::FocusSource ds;
                const bool dsFound = mv::focus_source(r.list.Get(), depth.Get(), ds) && ds.how == 1 &&
                                     ds.stateFrom == 1 && ds.state == D3D12_RESOURCE_STATE_COPY_SOURCE;
                const int staged = mv::focus_copy(r.list.Get(), ds, 1, oursD.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION toBack{depthBack.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                    fromDepth{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                toBack.PlacedFootprint = {0, dfp.Footprint};
                fromDepth.SubresourceIndex = 1;
                r.list->CopyTextureRegion(&toBack, 0, 0, 0, &fromDepth, nullptr);
                std::swap(db.Transition.StateBefore, db.Transition.StateAfter);
                r.list->ResourceBarrier(1, &db);
                D3D12_RESOURCE_BARRIER ob2{};
                ob2.Transition = {oursD.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &ob2);
                D3D12_TEXTURE_COPY_LOCATION toOurs{oursBack.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                    fromOurs{oursD.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                toOurs.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, fw, fh, 1, 256};
                r.list->CopyTextureRegion(&toOurs, 0, 0, 0, &fromOurs, nullptr);
                std::swap(ob2.Transition.StateBefore, ob2.Transition.StateAfter);
                r.list->ResourceBarrier(1, &ob2);
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                int depthWrong = 0, depthCovered = 0;
                {
                    float* dq = nullptr;
                    float* oq = nullptr;
                    depthBack->Map(0, nullptr, reinterpret_cast<void**>(&dq));
                    oursBack->Map(0, nullptr, reinterpret_cast<void**>(&oq));
                    const UINT dp = dfp.Footprint.RowPitch / 4;
                    for (UINT y = 0; y < fh; ++y)
                        for (UINT x = 0; x < fw; ++x) {
                            const float want = dq[y * dp + fw + x], got = oq[y * 64 + x];
                            depthWrong += got == want ? 0 : 1;
                            depthCovered += want < 1.0f ? 1 : 0;
                        }
                    depthBack->Unmap(0, nullptr);
                    oursBack->Unmap(0, nullptr);
                }
                // Carried: a list that doesn't move the depth (the list above closed with it back in DEPTH_WRITE).
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                mv::FocusSource carried, unknown;
                const bool carriedOk =
                    // (2 carried; 3 when exact: the list that left it already submitted on this list's queue)
                    mv::focus_source(r.list.Get(), depth.Get(), carried) &&
                    (carried.stateFrom == 2 || carried.stateFrom == 3) &&
                    carried.state == D3D12_RESOURCE_STATE_DEPTH_WRITE &&
                    mv::focus_copy(r.list.Get(), carried, 0, oursD.Get(), D3D12_RESOURCE_STATE_COPY_DEST) == 2;
                const bool unknownRefused =
                    mv::focus_source(r.list.Get(), eTex.Get(), unknown) && unknown.stateFrom == 0 &&
                    mv::focus_copy(r.list.Get(), unknown, 0, oursD.Get(), D3D12_RESOURCE_STATE_COPY_DEST) == 0;
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                const bool depthOk = dsFound && staged == 2 && depthWrong == 0 && depthCovered > 0 && carriedOk &&
                                     unknownRefused && mv::count(mv::kFocusCopies) == focusCopies0 + 2;
                std::printf(
                    "d3d12 multiview gate F1b dlss depth copy: found=%d staged=%d wrong=%d covered=%d "
                    "carried=%d unknown_refused=%d -> %s\n",
                    dsFound ? 1 : 0, staged, depthWrong, depthCovered, carriedOk ? 1 : 0, unknownRefused ? 1 : 0,
                    depthOk ? "PASS" : "CHECK (see the FAIL lines)");
                std::printf(
                    "d3d12 multiview gate F1b dlss depth copy control: a room texture no list moved, copied=%d "
                    "-> %s\n",
                    unknownRefused ? 0 : 1, unknownRefused ? "FAIL as it must" : "CHECK (copied)");
                check(depthOk && errors("dlss depth copy") == 0,
                      "dlss: a depth-stencil focus source copied out whole through the core's stage, its state from "
                      "the list or carried from the one closed last; a state never known refused");
            }
            // The focus shift: a pixel to the right moves slice 1's covered pixels of that eye a pixel right.
            auto covered = [&](const std::vector<float>& px, int eye) {
                std::vector<int> c;
                for (UINT y = 0; y < fh; ++y)
                    for (UINT x = eye * fw; x < (eye + 1) * fw; ++x)
                        if (px[(y * kAtlasW + x) * 4] != -1.0f) c.push_back(static_cast<int>(y * kAtlasW + x));
                return c;
            };
            record(true);
            const std::vector<float> plain = read_slice(r, colour.Get(), 1);
            mv::Geometry moved = g;
            moved.shift[0][0] = 1.0f;
            mv::frame_from(moved, 1.0, 0);
            record(true);
            const std::vector<float> shiftedPx = read_slice(r, colour.Get(), 1);
            mv::frame_from(g, 1.0, 0);
            std::vector<int> c0 = covered(plain, 0), cMoved = covered(shiftedPx, 0);
            for (int& i : c0) ++i;
            const bool shiftOk = !c0.empty() && c0 == cMoved && covered(plain, 1) == covered(shiftedPx, 1);
            check(shiftOk && errors("dlss shift") == 0,
                  "dlss: a focus shift of one pixel moves that eye's focus view a pixel right (the other's unchanged)");
            // Control: the stage off: no source, no hand-back.
            mv::set_stages(mv::kStagePost, true);
            mv::FocusSource offSrc;
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            const bool offRefused =
                !mv::focus_source(r.list.Get(), colour.Get(), offSrc) &&
                mv::focus_hand_back(r.list.Get(), cTex.Get(), 0, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
            r.list->Close();
            std::printf(
                "d3d12 multiview gate F1b dlss: sources=%d/%d/%d hand_backs=%llu now_wrong=%d copy_wrong=%d "
                "pass_wrong=%d shift=%d -> %s\n",
                srcItself ? 1 : 0, srcCopied ? 1 : 0, srcNone ? 1 : 0, static_cast<unsigned long long>(hands), nowWrong,
                copyWrong, passWrong, shiftOk ? 1 : 0,
                handsOk && srcItself && srcCopied && srcNone && shiftOk ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf("d3d12 multiview gate F1b dlss control: stage off, source and hand-back refused=%d -> %s\n",
                        offRefused ? 1 : 0, offRefused ? "FAIL as it must" : "CHECK (the control was served)");
            check(offRefused, "dlss: control, the stage off serves no source and no hand-back");
            // A room texture made with its whole mip chain (MipLevels 0): slice 1's mip 0 is subresource `mips`, not
            // 1. A hand-back into it lands there whole (with the mips taken as 1 it went into mip 1 of slice 0, past
            // that mip's size: an out-of-bounds copy the driver takes as it is without the debug layer).
            {
                mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
                D3D12_RESOURCE_DESC md = colour->GetDesc();
                md.MipLevels = 0;
                md.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                const uint64_t rooms0 = mv::count(mv::kRoomTextures), handsM0 = mv::count(mv::kHandBacks);
                ComPtr<ID3D12Resource> mipped, outT;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  IID_PPV_ARGS(&mipped));
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&outT));
                const UINT mips = mv::mip_count(md), slice1 = mv::subresource(0, 1, 0, mips, 2);
                uint64_t checked0 = 0, refused0 = 0, checked1 = 0, refused1 = 0;
                mv::validate_counts(checked0, refused0);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                // (no barrier of this list names it: the plain entry refuses, it never guesses a state; the caller
                // who knows it, as focus_aa does after the game's copy, hands it over)
                const uint64_t dropped0 = mv::count(mv::kHandBacksDropped);
                const int unknown = mv::focus_hand_back(r.list.Get(), mipped.Get(), 1, upscaled.Get(),
                                                        D3D12_RESOURCE_STATE_COPY_SOURCE);
                const bool refusedUnknown = unknown == 0 && mv::count(mv::kHandBacksDropped) == dropped0 + 1;
                std::printf(
                    "d3d12 multiview gate F1b hand-back state: a room texture's state unknown in the list: "
                    "handed=%d -> %s\n",
                    unknown, refusedUnknown ? "refused (no guessed state): PASS" : "CHECK (a state guessed)");
                check(refusedUnknown, "dlss: a hand-back into a room texture of unknown state is refused, not guessed");
                const int handed =
                    mv::hand_back_as(r.list.Get(), mipped.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                mv::validate_counts(checked1, refused1);
                const std::vector<float> mipPx =
                    read_slice(r, mipped.Get(), slice1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                const int mipWrong = rect_is(mipPx, 1, 0.75f);
                const int mipErrors = errors("dlss hand-back into a mipped room");
                const bool mipOk = mipped && mv::count(mv::kRoomTextures) == rooms0 + 1 && handed == 1 &&
                                   mv::count(mv::kHandBacks) == handsM0 + 1 && mipWrong == 0 && mipErrors == 0 &&
                                   refused1 == refused0 && checked1 > checked0;
                std::printf(
                    "d3d12 multiview gate F1b validate mips: room_mips=%u slice1_sub=%u handed=%d focus_wrong=%d "
                    "debug_errors=%d checked=%llu refused=%llu -> %s\n",
                    mips, slice1, handed, mipWrong, mipErrors, static_cast<unsigned long long>(checked1 - checked0),
                    static_cast<unsigned long long>(refused1 - refused0),
                    mipOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(mipOk,
                      "validate: a hand-back into a room texture made with its whole mip chain lands in slice "
                      "1's mip 0, no debug layer error, nothing refused");
                // Control: the index the mips taken as 1 gave (a bare 1: mip 1 of slice 0, half the size) is past
                // that mip for a focus view as large as the eye (the density cap) at eye 1's place.
                D3D12_RESOURCE_DESC wide = md;
                wide.DepthOrArraySize = 2;
                const D3D12_RESOURCE_DESC ud = perView->GetDesc();
                const D3D12_BOX ubox{0, 0, 0, kEye, kEye, 1};
                const char* oldWhy = slice1 != 1 && !mv::copy_fault(wide, slice1, kEye, 0, 0, ud, 0, &ubox)
                                         ? mv::copy_fault(wide, 1, kEye, 0, 0, ud, 0, &ubox)
                                         : nullptr;
                std::printf("d3d12 multiview gate F1b validate mips control: the old index 1 -> %s (%s)\n",
                            oldWhy ? "FAIL as it must" : "CHECK (the old index passed)", oldWhy ? oldWhy : "-");
                check(oldWhy != nullptr, "validate: control, the old slice-1 index of a mipped room is refused");
                // A focus copy whose rect is past the room: refused by the validation (nothing reaches D3D12), and
                // with it off the debug layer sees the same call (the control).
                auto copyPast = [&](bool validateOn, int& got, int& layerErrors, uint64_t& refusedNow) {
                    mv::set_validate(validateOn);
                    uint64_t c0 = 0, f0 = 0, c1 = 0, f1 = 0;
                    mv::validate_counts(c0, f0);
                    // (a list of its own: unvalidated, the debug layer fails its Close, and it is never run)
                    ComPtr<ID3D12CommandAllocator> a2;
                    ComPtr<ID3D12GraphicsCommandList> l2;
                    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a2));
                    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2.Get(), nullptr,
                                                IID_PPV_ARGS(&l2));
                    D3D12_RESOURCE_BARRIER mb{};
                    mb.Transition = {mipped.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_STATE_COPY_SOURCE};
                    l2->ResourceBarrier(1, &mb);
                    mv::FocusSource past;
                    got = -1;
                    if (mv::focus_source(l2.Get(), mipped.Get(), past) && past.stateFrom == 1) {
                        past.rect[1][0] = kAtlasW;  // (past the room's width)
                        got = mv::focus_copy(l2.Get(), past, 1, outT.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                    }
                    std::swap(mb.Transition.StateBefore, mb.Transition.StateAfter);
                    l2->ResourceBarrier(1, &mb);
                    if (SUCCEEDED(l2->Close()) && validateOn) {
                        ID3D12CommandList* lists[] = {l2.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    }
                    mv::validate_counts(c1, f1);
                    refusedNow = f1 - f0;
                    layerErrors =
                        errors(validateOn ? "a focus copy past the room, validated" : "the same, unvalidated");
                    mv::set_validate(true);
                };
                int gotOn = 0, gotOff = 0, errOn = 0, errOff = 0;
                uint64_t refOn = 0, refOff = 0;
                copyPast(true, gotOn, errOn, refOn);
                if (iq) copyPast(false, gotOff, errOff, refOff);  // (never an invalid copy run without the layer)
                const bool pastOk = gotOn == 0 && refOn == 1 && errOn == 0;
                std::printf("d3d12 multiview gate F1b validate refuse: copied=%d refused=%llu debug_errors=%d -> %s\n",
                            gotOn, static_cast<unsigned long long>(refOn), errOn,
                            pastOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(pastOk, "validate: a focus copy past the room refused, nothing reaches D3D12");
                const bool controlFails = !iq || (gotOff == 1 && refOff == 0 && errOff > 0);
                std::printf(
                    "d3d12 multiview gate F1b validate refuse control: validation off, copied=%d debug_errors=%d -> "
                    "%s\n",
                    gotOff, errOff, controlFails ? "FAIL as it must" : "CHECK (the control was served)");
                check(controlFails,
                      "validate: control, the same copy unvalidated reaches D3D12 (the debug layer errs)");
                mv::set_stages(mv::kStagePost, true);
            }
        }
        // A live resize of a veil: the game releases it and makes it again at a quarter (possibly at the same
        // address); ours for the old one retired with it, a new one made at the new size, the doubled draw still right.
        {
            mv::set_stages(mv::kStagePost, true);
            const uint64_t made0 = mv::count(mv::kVeilsMade), retired0 = mv::count(mv::kVeilsRetired);
            const void* oldAddress = veilTex.Get();
            D3D12_RESOURCE_DESC vq = veilTex->GetDesc();
            vq.Width = kAtlasW / 4;
            vq.Height = kEye / 4;
            veilTex.Reset();
            const uint64_t retiredAtRelease = mv::count(mv::kVeilsRetired) - retired0;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vq, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&veilTex));
            const bool sameAddress = veilTex.Get() == oldAddress;
            r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 101));
            const std::vector<float> scene1 = read_slice(r, colour.Get(), 1);  // (the scene the post reads now)
            postRecord(whole, false);
            const std::vector<float> rb1 = read_slice(r, bTex.Get(), 1);
            int resizeWrong = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x) {
                    const size_t i = (y * kAtlasW + x) * 4;
                    resizeWrong +=
                        close_to(rb1[i], scene1[i], 1e-4) && close_to(rb1[i + 1], scene1[i + 1], 1e-4) ? 0 : 1;
                }
            const bool resized = retiredAtRelease == 1 && mv::count(mv::kVeilsMade) == made0 + 1 && resizeWrong == 0;
            std::printf(
                "d3d12 multiview gate F1b veil resize: retired_at_release=%llu made=%llu same_address=%d "
                "draw_wrong=%d -> %s\n",
                static_cast<unsigned long long>(retiredAtRelease),
                static_cast<unsigned long long>(mv::count(mv::kVeilsMade) - made0), sameAddress ? 1 : 0, resizeWrong,
                resized ? "PASS" : "CHECK (see the FAIL lines)");
            if (!sameAddress)
                std::puts(
                    "note the resized veil didn't take the old one's address here (the same-address case is "
                    "the release's: ours retired with it)");
            check(resized && errors("veil resize") == 0,
                  "post: a veil released and made again at another size: ours retired with it, a new one made, the "
                  "doubled draw right");
        }
#include "multiview/service_leave_out_post.inl"
        // Control: the stage off (a mod that doesn't ask for it): slice 1 of the post's output stays as cleared.
        mv::set_stages(0, true);
        postRecord(whole, false);
        const std::vector<float> off1 = read_slice(r, bTex.Get(), 1);
        int offWrong = 0;
        for (UINT y = 0; y < areaH; ++y)
            for (UINT x = 0; x < areaW; ++x) {
                const size_t i = (y * kAtlasW + x) * 4;
                offWrong += close_to(off1[i], a1[i], 1e-4) ? 0 : 1;
            }
        std::printf("d3d12 multiview gate F1b post control: stage off, focus pixels wrong=%d of %u -> %s\n", offWrong,
                    areaW * areaH, offWrong > 0 ? "FAIL as it must" : "CHECK (the control passed)");
        check(offWrong > 0 && errors("post control") == 0, "post: control, the stage off leaves slice 1 unposted");
        mv::frame_from(g, 1.0, 0);
    }

    // ---- F1b stage 2 (per eye): a draw into one eye made again into that eye's focus view ----
    // A pipeline whose vertex shader isn't a stereo one (transparents, smoke, mirrors), drawn once per eye with that
    // eye's viewport: its per-eye twin is queued at its first per-eye draw, then each draw is made again into the eye's
    // focus view (two viewports, the eye's own constants). Slice 1 must hold both focus views as the stereo pass draws
    // them. Control: the stage off leaves the focus views empty.
    {
        mv::set_stages(mv::kStagePost | mv::kStagePerEye, true);
        const auto vs1 = dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
        one.VS = {vs1.data(), vs1.size()};
        ComPtr<ID3D12PipelineState> eyePso;
        r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&eyePso));
        auto perEyeRecord = [&]() {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), eyePso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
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
        const uint64_t twins0 = mv::count(mv::kPerEyeTwins), doubled0 = mv::count(mv::kPerEyeDoubled),
                       waiting0 = mv::count(mv::kPerEyeWaiting);
        perEyeRecord();  // (the first sight: the twin queued, the eyes only)
        const uint64_t waited = mv::count(mv::kPerEyeWaiting) - waiting0;
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kPerEyeTwins) == twins0 && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        mv::frame_from(g, 1.0, 0);
        perEyeRecord();
        const int eyesPerEye = wrong_eyes();
        const int focusPerEye = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        const uint64_t doubled = mv::count(mv::kPerEyeDoubled) - doubled0;
        std::snprintf(what, sizeof(what),
                      "per eye: twin made after its first per-eye draw (waited %llu); then both eyes' draws made "
                      "again into their focus views (%llu; eyes wrong %d, focus pixels wrong %d)",
                      static_cast<unsigned long long>(waited), static_cast<unsigned long long>(doubled), eyesPerEye,
                      focusPerEye);
        const bool perEyeOk = waited >= 1 && doubled == 2 && eyesPerEye == 0 && focusPerEye == 0;
        check(perEyeOk && errors("per eye") == 0, what);
        std::printf("d3d12 multiview gate F1b per-eye: waited=%llu doubled=%llu eyes_wrong=%d focus_wrong=%d -> %s\n",
                    static_cast<unsigned long long>(waited), static_cast<unsigned long long>(doubled), eyesPerEye,
                    focusPerEye, perEyeOk ? "PASS" : "CHECK (see the FAIL lines)");
#include "multiview/service_leave_out_draws.inl"
        // A per-eye draw whose pixel shader writes a UAV (an OIT list, a counter): never made again (it would write
        // twice); the eyes as drawn, the focus views left as cleared.
        {
            constexpr char kUavPixel[] = R"(
RWByteAddressBuffer H : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target { H.InterlockedAdd(0, 1); return float4(pos.xy, 0.0, 1.0); })";
            const auto uavPs = dxil::compile_hlsl(kUavPixel, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
            D3D12_ROOT_PARAMETER uavParams[2] = {rp, {}};
            uavParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            uavParams[1].Descriptor = {0, 0};
            const auto uBlob =
                serialize({2, uavParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
            ComPtr<ID3D12RootSignature> rootU;
            r.device->CreateRootSignature(0, uBlob.data(), uBlob.size(), IID_PPV_ARGS(&rootU));
            D3D12_GRAPHICS_PIPELINE_STATE_DESC ud = one;
            ud.pRootSignature = rootU.Get();
            ud.PS = {uavPs.data(), uavPs.size()};
            ComPtr<ID3D12PipelineState> uavPso;
            r.device->CreateGraphicsPipelineState(&ud, IID_PPV_ARGS(&uavPso));
            D3D12_RESOURCE_DESC ub = bd;
            ub.Width = 256;
            ub.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> counter;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ub, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              nullptr, IID_PPV_ARGS(&counter));
            const uint64_t kept0 = mv::count(mv::kPerEyeUavKept), doubledU0 = mv::count(mv::kPerEyeDoubled);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), uavPso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(rootU.Get());
            const float shift[4] = {};
            r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
            r.list->SetGraphicsRootUnorderedAccessView(1, counter->GetGPUVirtualAddress());
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
            r.list->IASetVertexBuffers(0, 1, &vbv);
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                r.list->RSSetViewports(1, &v);
                r.list->RSSetScissorRects(1, &sc);
                r.list->DrawInstanced(4, 2, 0, 0);  // (two instances: a scene draw, not a full-screen one)
            }
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const std::vector<float> u1 = read_slice(r, colour.Get(), 1);
            int uavTouched = 0;
            for (UINT y = 0; y < used.focusH; ++y)
                for (UINT x = 0; x < 2 * used.focusW; ++x) uavTouched += u1[(y * kAtlasW + x) * 4] == -1.0f ? 0 : 1;
            const uint64_t kept = mv::count(mv::kPerEyeUavKept) - kept0;
            const bool uavSingle =
                kept == 2 && mv::count(mv::kPerEyeDoubled) == doubledU0 && uavTouched == 0 && wrong_eyes() == 0;
            std::printf("d3d12 multiview gate F1b per-eye uav: kept=%llu focus_touched=%d -> %s\n",
                        static_cast<unsigned long long>(kept), uavTouched,
                        uavSingle ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf(
                "d3d12 multiview gate F1b per-eye uav control: the same draws without the UAV made again "
                "(doubled=%llu) -> %s\n",
                static_cast<unsigned long long>(doubled), doubled == 2 ? "FAIL as it must" : "CHECK");
            check(uavSingle && errors("per eye uav") == 0,
                  "per eye: a draw whose pixel shader writes a UAV stays eye only (never written twice)");
        }
        // Control: the stage off (a mod that doesn't ask for it): the per-eye draws stay eye only.
        mv::set_stages(mv::kStagePost, true);
        perEyeRecord();
        const int focusOff = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        std::printf("d3d12 multiview gate F1b per-eye control: stage off, focus pixels wrong=%d -> %s\n", focusOff,
                    focusOff > 0 ? "FAIL as it must" : "CHECK (the control passed)");
        check(focusOff > 0 && wrong_eyes() == 0 && errors("per eye control") == 0,
              "per eye: control, the stage off leaves the focus views empty (eyes still right)");
        mv::set_stages(0, true);
    }

    const uint64_t roomsBefore = mv::count(mv::kRoomsDropped);
    depth.Reset();
    check(mv::count(mv::kRoomsDropped) == roomsBefore + 1, "lifetime: a released room texture's record goes with it");
    check(errors("lifetimes") == 0, "service: no debug layer error after the lifetime steps");
    // The game's depth made again at its view at once: `dsv` still names the released one, and any pass recorded after
    // this point with it (a gate placed late) is stopped by the debug layer (exception 0x87D, the process gone).
    // Control: the depth as the lifetime step left it.
    {
        const bool releasedLeft = !depth;
        D3D12_RESOURCE_DESC dd = colour->GetDesc();
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                          IID_PPV_ARGS(&depth));
        if (depth) r.device->CreateDepthStencilView(depth.Get(), &dv, dsv);
        int lateWrong = -1;
        if (depth) {  // (never recorded with a released depth: that is the death this gate is about)
            record(true);
            lateWrong = wrong_eyes();
        }
        const int lateErrors = errors("late record");
        const bool lateOk = depth && lateWrong == 0 && lateErrors == 0;
        std::printf("d3d12 multiview gate late record: depth_alive=%d eyes_wrong=%d debug_errors=%d -> %s\n",
                    depth ? 1 : 0, lateWrong, lateErrors, lateOk ? "PASS" : "CHECK (a pass here binds a dead depth)");
        std::printf(
            "d3d12 multiview gate late record control: the depth as the lifetime step left it, alive=%d (a pass bound "
            "with its view: the debug layer raises 0x87D) -> %s\n",
            releasedLeft ? 0 : 1, releasedLeft ? "FAIL as it must" : "CHECK");
        check(lateOk && releasedLeft,
              "late record: the released depth made again at once, a pass recorded late binds a live depth");
    }

    // The launch cost: a game's launch makes its pipelines through our hooks (ACE: 1084 before its first frame). Ours
    // per pipeline, apart from D3D12's compile, timed as before a first frame.
    {
        const auto oneVs = dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
        one.VS = {oneVs.data(), oneVs.size()};
        constexpr int kOne = 300, kStereo = 30;
        mv::hook_timing(true);
        const mv::HookTime before = mv::hook_time(mv::kHookPipelines);
        int made = 0;
        for (int i = 0; i < kOne + kStereo; ++i) {
            ComPtr<ID3D12PipelineState> made1;
            made +=
                SUCCEEDED(r.device->CreateGraphicsPipelineState(i < kOne ? &one : &pd, IID_PPV_ARGS(&made1))) ? 1 : 0;
        }
        const mv::HookTime after = mv::hook_time(mv::kHookPipelines);
        mv::hook_timing(false);
        const uint64_t timed = after.calls - before.calls;
        const double oursUs = timed ? (after.oursMs - before.oursMs) * 1000.0 / static_cast<double>(timed) : 0.0;
        const double d3d12Us = timed ? (after.d3d12Ms - before.d3d12Ms) * 1000.0 / static_cast<double>(timed) : 0.0;
        // 50 us a pipeline: 54 ms for ACE's 1084 (the D launch's first frame came 32 s after its session).
        const bool cheap = made == kOne + kStereo && timed == static_cast<uint64_t>(made) && oursUs < 50.0;
        check(cheap, "launch cost: every pipeline timed, ours under 50 us each");
        std::printf(
            "d3d12 multiview gate F1a launch: pipelines=%d timed=%llu ours_us=%.2f slowest_ms=%.3f d3d12_us=%.0f -> "
            "%s\n",
            made, static_cast<unsigned long long>(timed), oursUs, after.slowestMs, d3d12Us,
            cheap ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: after the first frame nothing is timed (the per-call cost the launch line is made of stops there).
        int late = 0;
        for (int i = 0; i < 10; ++i) {
            ComPtr<ID3D12PipelineState> made1;
            late += SUCCEEDED(r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&made1))) ? 1 : 0;
        }
        const uint64_t lateTimed = mv::hook_time(mv::kHookPipelines).calls - after.calls;
        std::printf(
            "d3d12 multiview gate F1a launch control: %d pipelines after the first frame, timed=%llu -> %s\n", late,
            static_cast<unsigned long long>(lateTimed),
            lateTimed == static_cast<uint64_t>(late) ? "PASS (the control didn't fail: CHECK)" : "FAIL as it must");
        check(lateTimed == 0, "launch cost: nothing timed after the first frame");
    }
    // shader_dump on the multi-view path: the core's own copy switched on (the layer's config read does it), each
    // pipeline's shaders saved as the service sees them, also one it gives no twin (the root signature bisect off).
    // Control: the core's copy off (as when only the mod's copy was switched on): nothing saved.
    {
        static const char kDumpPs[] = R"(
float4 main(float4 pos : SV_Position) : SV_Target { return float4(0.271828, 0.314159, 0.141421, 1); })";
        const auto dps = dxil::compile_hlsl(kDumpPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC dd = pd;
        dd.PS = {dps.data(), dps.size()};
        char hex[40] = {};
        for (int i = 4; i < 20 && dps.size() >= 20; ++i)
            std::snprintf(hex + (i - 4) * 2, 3, "%02x", static_cast<uint8_t>(dps[i]));
        const std::filesystem::path file =
            std::filesystem::path(simqvfr::log_directory()) / L"shaders" / (std::string(hex) + ".dxil");
        std::error_code fileError;
        std::filesystem::remove(file, fileError);
        mv::set_touch(true, false);
        simqvfr::shader_dump_for_tests(false);
        {
            ComPtr<ID3D12PipelineState> p0;
            r.device->CreateGraphicsPipelineState(&dd, IID_PPV_ARGS(&p0));
        }
        const bool ctlSaved = std::filesystem::exists(file, fileError);
        simqvfr::shader_dump_for_tests(true);
        {
            ComPtr<ID3D12PipelineState> p1;
            r.device->CreateGraphicsPipelineState(&dd, IID_PPV_ARGS(&p1));
        }
        const bool saved = std::filesystem::exists(file, fileError);
        simqvfr::shader_dump_for_tests(false);
        mv::set_touch(true, true);
        std::printf(
            "d3d12 multiview gate shader dump: a pipeline left without a twin, its pixel shader saved=%d -> %s\n",
            saved, saved ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate shader dump control: the core's copy off, saved=%d -> %s\n", ctlSaved,
                    ctlSaved ? "CHECK (saved)" : "FAIL as it must");
        check(saved && !ctlSaved,
              "shader dump: the core's copy on saves the shaders the multi-view path sees, before any early return");
    }
