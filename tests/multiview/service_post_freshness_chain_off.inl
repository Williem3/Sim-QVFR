// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. No debug fallback, the final pass's stale input and its fill, and the post chain off with the input outside
// the room.
            // No debug fallback: no final pass (the image not submitted), only HDR intermediates doubled, for 31 frames
            // and with the scene drawn: the source is none, nothing composed (the periphery alone), never the debug
            // source; the final pass back takes over. Control: with a hold of 100 s, a frame without one keeps it.
            mv::set_source_hold(100000);
            mv::submitted(nullptr, 0);
            for (int i = 0; i < 4; ++i) {
                postRecord(whole, false);
                mv::frame_from(g, 1.0, 0);
            }
            const int kept = mv::post_source();
            mv::set_source_hold(0);
            int most = 0;
            for (int i = 0; i < 31; ++i) {
                postRecord(whole, false);
                mv::frame_from(g, 1.0, 0);
                most = std::max(most, mv::post_source());
            }
            record(true);  // (the scene drawn: the debug mode's source, never the post path's)
            mv::frame_from(g, 1.0, 0);
            const int after31 = mv::post_source();
            ID3D12Resource* fb = nullptr;
            D3D12_RESOURCE_STATES fbState{};
            const bool noImage = !mv::debug_image(fb, fbState);
            std::printf(
                "d3d12 multiview gate F1b no fallback control: a hold of 100 s, 4 frames without a final pass, "
                "source=%d -> %s\n",
                kept, kept == 2 ? "FAIL as it must" : "CHECK (let go)");
            mv::submitted(views, 2);
            tonemap();
            mv::frame_from(g, 1.0, 0);
            const int backTo = mv::post_source();
            const bool fallbackOk =
                kept == 2 && most < 3 && after31 == 0 && noImage && backTo == 2 && errors("final fallback") == 0;
            std::printf("d3d12 multiview gate F1b no fallback: most=%d source31=%d image=%d back=%d -> %s\n", most,
                        after31, noImage ? 0 : 1, backTo, fallbackOk ? "PASS" : "CHECK (see the FAIL lines)");
            check(fallbackOk,
                  "final pass: without one the periphery alone (never the debug source, nothing composed); the "
                  "final pass back takes over");
            // ---- The final pass's own input left stale: B written on slice 0 by a pass kept single (an odd viewport)
            // from the scene colour; C written by an unseen writer (an indirect dispatch: NGX's place) with B made
            // readable as its window opened; the final pass reads C. B's slice 1 is stale too, so C's is filled from
            // the nearest fresh ancestor, the scene colour: the focus image is the tonemap of the scene's slice 1.
            // Control: B written from no room texture and no stereo draw this frame: nothing to fill C from, held.
            // Then a stale read off the final pass's path (C read by a dispatch into D, the final pass reading the
            // scene colour) doesn't hold; the check runs with the debug source too.
            {
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 600), cpuAt(stage.Get(), 7),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // C, the veil, the exposure
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 601));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 602), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 610));  // no room texture
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 611));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 612), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                ComPtr<ID3D12CommandSignature> isig;
                const D3D12_INDIRECT_ARGUMENT_DESC iarg{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
                const D3D12_COMMAND_SIGNATURE_DESC isd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &iarg, 0};
                r.device->CreateCommandSignature(&isd, nullptr, IID_PPV_ARGS(&isig));
                D3D12_RESOURCE_DESC iad = bd;
                iad.Width = 256;
                ComPtr<ID3D12Resource> iargs;
                r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &iad, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&iargs));
                {
                    D3D12_DISPATCH_ARGUMENTS* a = nullptr;
                    iargs->Map(0, nullptr, reinterpret_cast<void**>(&a));
                    *a = {kAtlasW / 8, kEye / 8, 1};
                    iargs->Unmap(0, nullptr);
                }
                auto run = [&]() {
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                };
                auto begin = [&](ID3D12PipelineState* pso) {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), pso);
                    ID3D12DescriptorHeap* hs[] = {big.Get()};
                    r.list->SetDescriptorHeaps(1, hs);
                };
                // B on slice 0 only: a full-screen draw over a third of the atlas (kept single), from `table`.
                auto keptB = [&](UINT table) {
                    begin(postPso.Get());
                    D3D12_RESOURCE_BARRIER b3[3] = {};
                    b3[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    r.list->ResourceBarrier(3, b3);
                    r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
                    const D3D12_VIEWPORT third{0, 0, float(kAtlasW / 3), float(kEye), 0, 1};
                    const D3D12_RECT sc{0, 0, LONG(kAtlasW / 3), LONG(kEye)};
                    r.list->RSSetViewports(1, &third);
                    r.list->RSSetScissorRects(1, &sc);
                    r.list->SetGraphicsRootSignature(gRoot.Get());
                    r.list->SetGraphicsRootDescriptorTable(0, gpuAt(table));
                    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    r.list->DrawInstanced(3, 1, 0, 0);
                    for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(3, b3);
                    run();
                };
                // C written by an unseen writer (B into C, indirect), B made readable as C's window opens.
                auto unseenC = [&]() {
                    begin(nullptr);
                    D3D12_RESOURCE_BARRIER open[2] = {};
                    open[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                    open[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                    r.list->ResourceBarrier(2, open);
                    r.list->SetPipelineState(csPso2.Get());
                    r.list->SetComputeRootSignature(cRoot.Get());
                    r.list->SetComputeRootDescriptorTable(0, gpuAt(200));
                    r.list->ExecuteIndirect(isig.Get(), 1, iargs.Get(), 0, nullptr, 0);
                    for (auto& x : open) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(2, open);
                    run();
                };
                // The final pass reading C (table 600) into the submitted image.
                auto tonemapC = [&]() {
                    begin(tonemapPso.Get());
                    D3D12_RESOURCE_BARRIER b3[3] = {};
                    b3[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    r.list->ResourceBarrier(3, b3);
                    r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                    const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                    r.list->RSSetViewports(1, &whole);
                    r.list->RSSetScissorRects(1, &sc);
                    r.list->SetGraphicsRootSignature(gRoot.Get());
                    r.list->SetGraphicsRootDescriptorTable(0, gpuAt(600));
                    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    r.list->DrawInstanced(3, 1, 0, 0);
                    for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(3, b3);
                    run();
                };
                // C read by a doubled dispatch into D (off the final pass's path when the final pass reads the scene).
                auto cIntoD = [&]() {
                    begin(nullptr);
                    D3D12_RESOURCE_BARRIER fb[2] = {};
                    fb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                    fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                    r.list->ResourceBarrier(2, fb);
                    r.list->SetPipelineState(finalPso.Get());
                    r.list->SetComputeRootSignature(cRoot.Get());
                    r.list->SetComputeRootDescriptorTable(0, gpuAt(500));
                    r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                    for (auto& x : fb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(2, fb);
                    run();
                };
                auto sliceDiff = [&](ID3D12Resource* a, ID3D12Resource* b) {  // slice 1s in the focus area
                    const std::vector<float> a1 = read_slice(r, a, 1), b1 = read_slice(r, b, 1);
                    int wrong = 0;
                    for (UINT y = 0; y < used.focusH; ++y)
                        for (UINT x = 0; x < 2 * used.focusW; ++x)
                            for (int c = 0; c < 4; ++c)
                                wrong += a1[(y * kAtlasW + x) * 4 + c] == b1[(y * kAtlasW + x) * 4 + c] ? 0 : 1;
                    return wrong;
                };
                mv::submitted(views, 2);
                // The expected focus image: the pass over the scene colour into B (both slices).
                record(true);
                mv::frame_from(g, 1.0, 0);
                postRecord(whole, false);
                const std::vector<float> want1 = read_slice(r, bTex.Get(), 1);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                record(true);  // (this frame: the scene drawn, then B kept single, C unseen, the final pass on C)
                keptB(100);
                unseenC();
                const uint64_t held0 = mv::count(mv::kPostHeld);
                tonemapC();
                mv::frame_from(g, 1.0, 0);
                const int cWrong = sliceDiff(cTex.Get(), colour.Get());
                const bool notHeld = mv::count(mv::kPostHeld) == held0;
                const int source = mv::post_source();
                int fillImageWrong = -1;
                ID3D12Resource* fillImg = nullptr;
                D3D12_RESOURCE_STATES fillState{};
                if (mv::debug_image(fillImg, fillState) && fillImg && fillImg->GetDesc().Width == areaW) {
                    const std::vector<uint8_t> q = bytes8(fillImg, fillState, areaW, areaH, fillImg->GetDesc().Format);
                    fillImageWrong = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                fillImageWrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                           srgb(want1[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                                      ? 0
                                                      : 1;
                }
                // Control: B from no room texture, no stereo draw this frame: C can't be filled, the image held.
                keptB(610);
                unseenC();
                const uint64_t held1 = mv::count(mv::kPostHeld);
                tonemapC();
                mv::frame_from(g, 1.0, 0);
                const bool ctlHeld = mv::count(mv::kPostHeld) > held1;
                ID3D12Resource* ctlImg = nullptr;
                const bool ctlShown = mv::debug_image(ctlImg, fillState) && ctlImg;
                std::printf(
                    "d3d12 multiview gate F1b final input fill control: no fresh ancestor, held=%d shown=%d -> %s\n",
                    ctlHeld ? 1 : 0, ctlShown ? 1 : 0,
                    ctlHeld && !ctlShown ? "FAIL as it must" : "CHECK (filled or shown)");
                const bool fillOk = cWrong == 0 && notHeld && source == 2 && fillImageWrong == 0 && ctlHeld &&
                                    !ctlShown && errors("final input fill") == 0;
                std::printf(
                    "d3d12 multiview gate F1b final input fill: c_slice1_wrong=%d held=%d source=%d image_wrong=%d of "
                    "%u -> %s\n",
                    cWrong, notHeld ? 0 : 1, source, fillImageWrong, areaW * areaH * 3,
                    fillOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(fillOk,
                      "freshness: the final pass's input left stale by an unseen writer whose input is stale too is "
                      "filled from the nearest fresh ancestor (the scene colour): the focus image is the tonemap of "
                      "the scene's slice 1; with none, held");
                // Off the path: C stale (no fill possible) read by a dispatch into D; the final pass reads the scene.
                mv::frame_from(g, 1.0, 0);
                keptB(610);
                unseenC();
                cIntoD();
                const uint64_t held2 = mv::count(mv::kPostHeld);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                const bool offFree = mv::count(mv::kPostHeld) == held2 && mv::post_source() == 2;
                std::printf(
                    "d3d12 multiview gate F1b stale off the final path: held=%d source=%d -> %s (its control: the "
                    "final input fill control, the same stale C on the path, held)\n",
                    offFree ? 0 : 1, mv::post_source(), offFree && ctlHeld ? "PASS" : "CHECK (held off the path)");
                check(offFree && ctlHeld && errors("stale off path") == 0,
                      "pass graph: a stale room the final pass never reads (by this frame's writes and reads) doesn't "
                      "hold the focus image; one it reads does");
                // The check with another source: no final pass drawn (the image submitted), a display-format output
                // doubled (the post chain's room output), its image handed and checked. Control: the check off.
                int lastSource = -1;
                const uint32_t checks0 = mv::check_count(lastSource);
                for (int i = 0; i < 4; ++i) {
                    postRecord(whole, false, true);
                    mv::frame_from(g, 1.0, 0);
                }
                ID3D12Resource* dimg = nullptr;
                mv::debug_image(dimg, fillState);
                const bool ctlNone = mv::check_count(lastSource) == checks0;
                std::printf("d3d12 multiview gate F1b check any source control: the check off, checks=%u -> %s\n",
                            mv::check_count(lastSource) - checks0, ctlNone ? "FAIL as it must" : "CHECK (checked)");
                mv::set_check(true);
                postRecord(whole, false, true);
                mv::frame_from(g, 1.0, 0);
                const bool composed = mv::debug_image(dimg, fillState) && dimg;
                uint32_t checks = 0;
                for (int i = 0; i < 20 && (checks = mv::check_count(lastSource)) == checks0; ++i) {
                    r.wait();
                    postRecord(whole, false, true);
                    mv::frame_from(g, 1.0, 0);
                    mv::debug_image(dimg, fillState);
                }
                const bool anyOk =
                    composed && checks > checks0 && lastSource == 1 && ctlNone && errors("check any source") == 0;
                std::printf("d3d12 multiview gate F1b check any source: composed=%d checks=%u source=%d -> %s\n",
                            composed ? 1 : 0, checks - checks0, lastSource, anyOk ? "PASS" : "CHECK (see above)");
                check(anyOk,
                      "check: run with the focus image as handed for another source too (a room output), not only "
                      "the final pass's");
                mv::set_check(false);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                // ---- The post chain off (the default): the same frame (the scene drawn, B kept single, C by an
                // unseen writer, the final pass on C). The final pass's colour read is our copy of the stereo-drawn
                // scene colour's slice 1, the room its input C descends from by the pass graph (C <- B <- the scene):
                // the focus image is the final pass's tonemap of the scene's slice 1, as the eye's tonemap of the
                // same scene content. Control: no stereo pass for 6 frames (no copy within 2 frames): the final pass
                // stays single, the source none, nothing composed.
                mv::set_post_chain(false);
                auto chainOffFrame = [&](bool scene) {
                    if (scene) record(true);
                    keptB(100);
                    unseenC();
                    tonemapC();
                    mv::frame_from(g, 1.0, 0);
                };
                chainOffFrame(true);  // (the scene chosen at the final pass: copied from the next stereo pass on)
                const uint64_t offPasses0 = mv::final_passes();
                chainOffFrame(true);
                const bool offDoubled = mv::final_passes() > offPasses0;
                const int offSource = mv::post_source();
                const bool sceneIsColour = mv::scene_room() == static_cast<const void*>(colour.Get());
                int offWrong = -1;
                ID3D12Resource* offImg = nullptr;
                if (mv::debug_image(offImg, fillState) && offImg && offImg->GetDesc().Width == areaW) {
                    const std::vector<uint8_t> q = bytes8(offImg, fillState, areaW, areaH, offImg->GetDesc().Format);
                    offWrong = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                offWrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                     srgb(want1[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                                ? 0
                                                : 1;
                }
                const bool offOk =
                    offDoubled && offSource == 2 && sceneIsColour && offWrong == 0 && errors("post chain off") == 0;
                std::printf(
                    "d3d12 multiview gate F1b chain off: doubled=%d source=%d scene_is_colour=%d image_wrong=%d of %u "
                    "-> %s\n",
                    offDoubled ? 1 : 0, offSource, sceneIsColour ? 1 : 0, offWrong, areaW * areaH * 3,
                    offOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(offOk,
                      "chain off: the final pass's input substituted with the stereo scene colour's slice 1 (found by "
                      "its lineage) gives the eye's tonemap for the same scene content");
                uint64_t lastPasses = 0;
                for (int i = 0; i < 6; ++i) {
                    lastPasses = mv::final_passes();
                    chainOffFrame(false);
                }
                const bool ctlSingle = mv::final_passes() == lastPasses;
                ID3D12Resource* ctlOffImg = nullptr;
                const bool ctlOffShown = mv::debug_image(ctlOffImg, fillState);
                const bool ctlOff = ctlSingle && mv::post_source() == 0 && !ctlOffShown;
                std::printf(
                    "d3d12 multiview gate F1b chain off control: no stereo pass for 6 frames, doubled=%d source=%d "
                    "shown=%d -> %s\n",
                    ctlSingle ? 0 : 1, mv::post_source(), ctlOffShown ? 1 : 0,
                    ctlOff ? "FAIL as it must" : "CHECK (drawn from an old copy)");
                check(ctlOff && errors("post chain off control") == 0,
                      "chain off: no scene copy within 2 frames: the final pass stays single, the periphery alone");
                // ---- The chain off, the final pass's input outside the room (rooms for render targets and depth only:
                // a compute pass's output): N written by a dispatch from the scene colour, made by the game but no room
                // (made in our scope here, as ace_multiview_rooms_extra=0 leaves it); the final pass reads N. Its input
                // is chosen among all its 2D reads, traced to the scene colour by the pass graph, and its view swapped
                // to our copy of the scene's slice 1: the focus image is the tonemap of the scene's slice 1. Control:
                // the input chosen among room reads only (the old way): none, the final pass single, no image.
                {
                    ComPtr<ID3D12Resource> nTex;
                    D3D12_RESOURCE_DESC nd = colour->GetDesc();
                    nd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    {
                        const mv::OwnScope own;  // (no room: as an atlas-size UAV texture is with rooms_extra=0)
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &nd,
                                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(&nTex));
                    }
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 800), cpuAt(stage.Get(), 0),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // the scene colour
                    r.device->CreateUnorderedAccessView(nTex.Get(), nullptr, &uv2, cpuAt(big.Get(), 801));
                    r.device->CreateShaderResourceView(nTex.Get(), &sv2, cpuAt(big.Get(), 810));
                    r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 811));
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 812), cpuAt(stage.Get(), 2),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // the exposure
                    auto writeN = [&]() {  // N = the scene colour, by a dispatch (the graph: N <- the scene)
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->SetPipelineState(finalPso.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(800));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto tonemapN = [&]() {  // the final pass reading N (table 810) into the submitted image
                        begin(tonemapPso.Get());
                        D3D12_RESOURCE_BARRIER b3[3] = {};
                        b3[0].Transition = {nTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(3, b3);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(810));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(3, b3);
                        run();
                    };
                    auto nFrame = [&]() {
                        record(true);
                        writeN();
                        tonemapN();
                        mv::frame_from(g, 1.0, 0);
                    };
                    auto image_wrong = [&]() {
                        ID3D12Resource* img = nullptr;
                        if (!mv::debug_image(img, fillState) || !img || img->GetDesc().Width != areaW) return -1;
                        const std::vector<uint8_t> q = bytes8(img, fillState, areaW, areaH, img->GetDesc().Format);
                        int wrong = 0;
                        for (UINT y = 0; y < areaH; ++y)
                            for (UINT x = 0; x < areaW; ++x)
                                for (int c = 0; c < 3; ++c)
                                    wrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                      srgb(want1[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                                 ? 0
                                                 : 1;
                        return wrong;
                    };
                    // Control first (the old way), then the new.
                    mv::final_input_rooms_only(true);
                    uint64_t ctlPasses = 0;
                    for (int i = 0; i < 3; ++i) {
                        ctlPasses = mv::final_passes();
                        nFrame();
                    }
                    const bool oldSingle = mv::final_passes() == ctlPasses;
                    const int oldSource = mv::post_source(), oldWrong = image_wrong();
                    mv::final_input_rooms_only(false);
                    nFrame();  // (the scene chosen at the final pass: copied from the next stereo pass on)
                    const uint64_t nPasses0 = mv::final_passes();
                    nFrame();
                    const bool nDoubled = mv::final_passes() > nPasses0;
                    const int nSource = mv::post_source(), nWrong = image_wrong();
                    const bool nScene = mv::scene_room() == static_cast<const void*>(colour.Get());
                    const bool nOk = nDoubled && nSource == 2 && nScene && nWrong == 0 && errors("final input") == 0;
                    std::printf(
                        "d3d12 multiview gate F1 final input outside the room: doubled=%d source=%d "
                        "scene_is_colour=%d image_wrong=%d of %u -> %s\n",
                        nDoubled ? 1 : 0, nSource, nScene ? 1 : 0, nWrong, areaW * areaH * 3,
                        nOk ? "PASS" : "CHECK (see the FAIL lines)");
                    const bool oldFails = oldSingle && (oldWrong != 0);
                    std::printf(
                        "d3d12 multiview gate F1 final input outside the room control: input among room reads only, "
                        "doubled=%d source=%d image_wrong=%d -> %s\n",
                        oldSingle ? 0 : 1, oldSource, oldWrong,
                        oldFails ? "FAIL as it must" : "CHECK (the old way found it: the check can't tell)");
                    check(nOk && oldFails,
                          "chain off: the final pass's input outside the room (a compute pass's output) traced to "
                          "the scene colour and read as its slice 1: the focus image is the tonemap of the scene's "
                          "slice 1; chosen among room reads only, none");
                    // ---- The chain off with a display tail (ACE on track: FXAA after the tonemap): N from the scene
                    // by a dispatch, the tonemap over N into L (a display-referred room), the final pass a copy of L
                    // into the submitted image. The tonemap is made again on slice 1 fed from the scene copy, the
                    // final pass reads L's slice 1: the focus image is the tonemap of the scene's slice 1. Control:
                    // no tail (the old way): the copy fed the HDR scene copy, the tonemap skipped, a wrong image.
                    constexpr char kCopyPs[] = R"(
Texture2D<float4> A : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target { return A.Load(int3(pos.xy, 0)); })";
                    const auto cps = dxil::compile_hlsl(kCopyPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC cpp = fp;
                    cpp.PS = {cps.data(), cps.size()};
                    cpp.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    ComPtr<ID3D12PipelineState> copyPso;
                    r.device->CreateGraphicsPipelineState(&cpp, IID_PPV_ARGS(&copyPso));
                    D3D12_RESOURCE_DESC ld = colour->GetDesc();
                    ld.DepthOrArraySize = 1;
                    ld.MipLevels = 1;
                    ld.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    ld.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                    ComPtr<ID3D12Resource> lTex, l3Tex;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&lTex));
                    D3D12_RESOURCE_DESC l3d = ld;
                    l3d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    l3d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &l3d,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&l3Tex));
                    ComPtr<ID3D12DescriptorHeap> lHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC lhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&lhd, IID_PPV_ARGS(&lHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE lRtv = lHeap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_RENDER_TARGET_VIEW_DESC lv{};
                    lv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    lv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    r.device->CreateRenderTargetView(lTex.Get(), &lv, lRtv);
                    D3D12_SHADER_RESOURCE_VIEW_DESC ls = sv2;
                    ls.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    D3D12_SHADER_RESOURCE_VIEW_DESC l3s = sv2;
                    l3s.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    for (UINT k = 0; k < 3; ++k) {  // (the copy reads L only: its table L three times)
                        r.device->CreateShaderResourceView(lTex.Get(), &ls, cpuAt(big.Get(), 900 + k));
                        r.device->CreateShaderResourceView(l3Tex.Get(), &l3s, cpuAt(big.Get(), 910 + k));
                    }
                    r.device->CreateShaderResourceView(nTex.Get(), &sv2, cpuAt(big.Get(), 920));  // L3 = N
                    D3D12_UNORDERED_ACCESS_VIEW_DESC l3u = uv2;
                    l3u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    r.device->CreateUnorderedAccessView(l3Tex.Get(), nullptr, &l3u, cpuAt(big.Get(), 921));
                    const bool lRoom = mv::is_room(lTex.Get()) && mv::is_room(l3Tex.Get());
                    // The tonemap over N (table 810) into `into`.
                    auto tonemapInto = [&](ID3D12Resource* into, D3D12_CPU_DESCRIPTOR_HANDLE rtv) {
                        begin(tonemapPso.Get());
                        D3D12_RESOURCE_BARRIER b3[3] = {};
                        b3[0].Transition = {nTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(3, b3);
                        (void)into;
                        r.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(810));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(3, b3);
                        run();
                    };
                    // The final pass: `from` (table `at`) copied into the submitted image.
                    auto copyFinal = [&](ID3D12Resource* from, UINT at) {
                        begin(copyPso.Get());
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {from, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(at));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto l3FromN = [&]() {  // L3 written by a dispatch from N (no draw: no tail pass)
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b2[2] = {};
                        b2[0].Transition = {nTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        b2[1].Transition = {l3Tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                        r.list->ResourceBarrier(2, b2);
                        r.list->SetPipelineState(finalPso.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(920));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        for (auto& x : b2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(2, b2);
                        run();
                    };
                    auto tailFrame = [&](bool roomL) {
                        record(true);
                        writeN();
                        if (roomL)
                            tonemapInto(lTex.Get(), lRtv);
                        else
                            l3FromN();
                        copyFinal(roomL ? lTex.Get() : l3Tex.Get(), roomL ? 900 : 910);
                        mv::frame_from(g, 1.0, 0);
                    };
                    // Control first: no tail (the old way). (D5: the final pass's pipeline changes here: one line.)
                    const int path0 = log_count_here("the game's AA or post path changed");
                    mv::display_tail_off(true);
                    tailFrame(true);
                    const int path1 = log_count_here("the game's AA or post path changed");
                    for (int i = 0; i < 2; ++i) tailFrame(true);
                    const int path2 = log_count_here("the game's AA or post path changed");
                    std::printf("d3d12 multiview gate F1 post path line: the final pipeline changed, lines %d -> %s\n",
                                path1 - path0, path1 > path0 ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate F1 post path line control: unchanged for 2 frames, lines %d -> %s\n",
                        path2 - path1, path2 == path1 ? "FAIL as it must" : "CHECK (said again)");
                    check(path1 > path0 && path2 == path1,
                          "post: one line when the final pass's pipeline (the game's AA or post path) changes, none "
                          "while it doesn't");
                    const uint64_t oldTailPasses = mv::final_passes();
                    tailFrame(true);
                    const bool oldTailDoubled = mv::final_passes() > oldTailPasses;
                    const int oldTailWrong = image_wrong();
                    mv::display_tail_off(false);
                    for (int i = 0; i < 3; ++i) tailFrame(true);  // (the tail found, then made again)
                    const uint64_t tailPasses0 = mv::final_passes();
                    tailFrame(true);
                    const bool tailDoubled = mv::final_passes() > tailPasses0;
                    const int tailSource = mv::post_source(), tailWrong = image_wrong();
                    const bool tailOk =
                        lRoom && tailDoubled && tailSource == 2 && tailWrong == 0 && errors("display tail") == 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail: l_room=%d doubled=%d source=%d image_wrong=%d of %u "
                        "-> %s\n",
                        lRoom ? 1 : 0, tailDoubled ? 1 : 0, tailSource, tailWrong, areaW * areaH * 3,
                        tailOk ? "PASS" : "CHECK (see the FAIL lines)");
                    const bool oldTailFails = oldTailDoubled && oldTailWrong > 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail control: no tail, the copy fed the HDR scene copy, "
                        "doubled=%d image_wrong=%d -> %s\n",
                        oldTailDoubled ? 1 : 0, oldTailWrong,
                        oldTailFails ? "FAIL as it must" : "CHECK (the old way right: the check can't tell)");
                    check(tailOk && oldTailFails,
                          "chain off, a display-referred final input: its display tail (the tonemap into a room) made "
                          "again on slice 1 from the scene copy, the final pass on its slice 1: the focus image is "
                          "the tonemap of the scene's slice 1; without the tail, a wrong image");
                    // The display tail's other shapes. Each image compared with its expected one (sRGB-encoded, as
                    // the swap chain image holds it); an 8-bit UNORM image in between holds linear values, so those
                    // compare within 4/255 (its quantization near black, sRGB-encoded).
                    auto wrongAgainst = [&](const std::vector<float>& want, double tol, float scale) {
                        ID3D12Resource* img = nullptr;
                        if (!mv::debug_image(img, fillState) || !img || img->GetDesc().Width != areaW) return -1;
                        const std::vector<uint8_t> q = bytes8(img, fillState, areaW, areaH, img->GetDesc().Format);
                        int wrong = 0;
                        for (UINT y = 0; y < areaH; ++y)
                            for (UINT x = 0; x < areaW; ++x)
                                for (int c = 0; c < 3; ++c)
                                    wrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                      srgb(want[(y * kAtlasW + x) * 4 + c] * scale), tol)
                                                 ? 0
                                                 : 1;
                        return wrong;
                    };
                    // (1) L3, a room, written by a dispatch from the scene colour (x 0.001): a dispatch tail pass (the
                    // head) made again on slice 1 from the scene copy. Control: no tail: the copy fed the HDR scene
                    // copy, a wrong image.
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 960), cpuAt(stage.Get(), 0),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // the scene colour
                    r.device->CreateUnorderedAccessView(l3Tex.Get(), nullptr, &l3u, cpuAt(big.Get(), 961));  // L3
                    auto l3Scaled = [&]() {
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b2[2] = {};
                        b2[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        b2[1].Transition = {l3Tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                        r.list->ResourceBarrier(2, b2);
                        r.list->SetPipelineState(csPso2.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(960));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        for (auto& x : b2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(2, b2);
                        run();
                    };
                    auto roomDispatchFrame = [&]() {
                        record(true);
                        l3Scaled();
                        copyFinal(l3Tex.Get(), 910);
                        mv::frame_from(g, 1.0, 0);
                    };
                    record(true);
                    const std::vector<float> scene1 = read_slice(r, colour.Get(), 1);
                    mv::frame_from(g, 1.0, 0);
                    mv::display_tail_off(true);
                    for (int i = 0; i < 3; ++i) roomDispatchFrame();
                    const int r3Old = wrongAgainst(scene1, 4.0 / 255, 0.001f);
                    mv::display_tail_off(false);
                    for (int i = 0; i < 3; ++i) roomDispatchFrame();
                    const uint64_t r3Passes0 = mv::final_passes();
                    roomDispatchFrame();
                    const bool r3Doubled = mv::final_passes() > r3Passes0;
                    const int r3Wrong = wrongAgainst(scene1, 4.0 / 255, 0.001f);
                    const bool r3Ok = r3Doubled && r3Wrong == 0 && errors("display tail dispatch room") == 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail dispatch into a room: doubled=%d image_wrong=%d of %u -> "
                        "%s\n",
                        r3Doubled ? 1 : 0, r3Wrong, areaW * areaH * 3, r3Ok ? "PASS" : "CHECK (see the FAIL lines)");
                    std::printf(
                        "d3d12 multiview gate F1 display tail dispatch into a room control: no tail, image_wrong=%d -> "
                        "%s\n",
                        r3Old, r3Old != 0 ? "FAIL as it must" : "CHECK (right anyway)");
                    check(r3Ok && r3Old != 0,
                          "chain off: a display tail pass that is a dispatch into a room (the tonemap's place) made "
                          "again on slice 1 from the scene copy; without the tail, a wrong image");
                    // (2) The tonemap into X2, an sRGB render target outside the room, the copy reads X2: the tonemap
                    // made again into ours, the copy reads ours. Control: no texture of ours (the tail refused, as
                    // before this change): the final pass single, no image.
                    // (3) The tonemap into L (a room), a dispatch copies L into X, a UAV-only UNORM texture outside the
                    // room, the copy reads X: the dispatch made again into ours. Control: no texture of ours, refused.
                    // (the game's, made while rooms are off: live textures outside the room)
                    ComPtr<ID3D12Resource> x2Tex, xTex;
                    mv::set_touch(false, true);
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&x2Tex));
                    D3D12_RESOURCE_DESC xd = ld;
                    xd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    xd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &xd,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      IID_PPV_ARGS(&xTex));
                    mv::set_touch(true, true);
                    ComPtr<ID3D12DescriptorHeap> xHeap;
                    r.device->CreateDescriptorHeap(&lhd, IID_PPV_ARGS(&xHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE x2Rtv = xHeap->GetCPUDescriptorHandleForHeapStart();
                    r.device->CreateRenderTargetView(x2Tex.Get(), &lv, x2Rtv);
                    // (views made in the CPU heap and copied, as a game does: a texture outside the room)
                    r.device->CreateShaderResourceView(x2Tex.Get(), &ls, cpuAt(stage.Get(), 13));
                    r.device->CreateShaderResourceView(xTex.Get(), &l3s, cpuAt(stage.Get(), 14));
                    r.device->CreateUnorderedAccessView(xTex.Get(), nullptr, &l3u, cpuAt(stage.Get(), 15));
                    for (UINT k = 0; k < 3; ++k) {
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 930 + k), cpuAt(stage.Get(), 13),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 950 + k), cpuAt(stage.Get(), 14),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                    r.device->CreateShaderResourceView(lTex.Get(), &ls, cpuAt(big.Get(), 940));  // L (a room)
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 941), cpuAt(stage.Get(), 15),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    auto copyFrom = [&](ID3D12Resource* from, UINT at, D3D12_RESOURCE_STATES st) {
                        begin(copyPso.Get());
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {from, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st,
                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(at));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto lIntoX = [&]() {  // the dispatch: L copied into X
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {lTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->SetPipelineState(finalPso.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(940));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto plainDrawFrame = [&]() {
                        record(true);
                        writeN();
                        tonemapInto(x2Tex.Get(), x2Rtv);
                        copyFrom(x2Tex.Get(), 930, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        mv::frame_from(g, 1.0, 0);
                    };
                    auto plainDispatchFrame = [&]() {
                        record(true);
                        writeN();
                        tonemapInto(lTex.Get(), lRtv);
                        lIntoX();
                        copyFrom(xTex.Get(), 950, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        mv::frame_from(g, 1.0, 0);
                    };
                    const bool xOutside = !mv::is_room(x2Tex.Get()) && !mv::is_room(xTex.Get());
                    auto runCase = [&](auto frame, double tol, int& wrong, bool& doubled, bool& ctlSingle) {
                        mv::tail_ours_off(true);  // (control first: no texture of ours)
                        for (int i = 0; i < 3; ++i) frame();
                        const uint64_t c0 = mv::final_passes();
                        for (int i = 0; i < 2; ++i) frame();
                        ctlSingle = mv::final_passes() == c0;
                        mv::tail_ours_off(false);
                        for (int i = 0; i < 3; ++i) frame();  // (the tail found, ours made, drawn)
                        const uint64_t p0 = mv::final_passes();
                        frame();
                        doubled = mv::final_passes() > p0;
                        wrong = wrongAgainst(want1, tol, 1.0f);
                    };
                    int x2Wrong = -1, xWrong = -1;
                    bool x2Doubled = false, xDoubled = false, x2Ctl = false, xCtl = false;
                    runCase(plainDrawFrame, 1.5 / 255, x2Wrong, x2Doubled, x2Ctl);
                    runCase(plainDispatchFrame, 4.0 / 255, xWrong, xDoubled, xCtl);
                    const int oursErrors = errors("display tail ours");
                    const bool oursOk =
                        xOutside && x2Doubled && x2Wrong == 0 && xDoubled && xWrong == 0 && oursErrors == 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail ours: outside_the_room=%d; a draw into one: doubled=%d "
                        "image_wrong=%d; a dispatch into one: doubled=%d image_wrong=%d (of %u) -> %s\n",
                        xOutside ? 1 : 0, x2Doubled ? 1 : 0, x2Wrong, xDoubled ? 1 : 0, xWrong, areaW * areaH * 3,
                        oursOk ? "PASS" : "CHECK (see the FAIL lines)");
                    std::printf(
                        "d3d12 multiview gate F1 display tail ours control: no texture of ours, the final pass single "
                        "(draw %d, dispatch %d) -> %s\n",
                        x2Ctl ? 1 : 0, xCtl ? 1 : 0, x2Ctl && xCtl ? "FAIL as it must" : "CHECK (drawn)");
                    check(oursOk && x2Ctl && xCtl,
                          "chain off: a display tail texture outside the room (a draw's target, a dispatch's UAV): "
                          "its pass made again into a texture of ours, the next pass reads ours: the focus image the "
                          "tonemap of the scene's slice 1; without ours, refused");
                }
