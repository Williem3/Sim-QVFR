// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. The post chain's focus image, the final pass into the submitted image and the start of focus_aa's deferred
// redraw.
        // The focus image: slice 1 of the last doubled pass's output in a display format (D, C copied into UNORM), as
        // it is. Control: a frame whose doubled outputs are all HDR intermediates holds it.
        mv::set_stages(mv::kStagePost, false);
        postRecord(whole, false);
        mv::frame_from(g, 1.0, 0);  // (only C, a float output: no display output, the image held)
        ID3D12Resource* heldImage = nullptr;
        D3D12_RESOURCE_STATES heldState{};
        const bool hdrHeld = !mv::debug_image(heldImage, heldState) && mv::count(mv::kPostHeld) > 0;
        {  // (the held line says apart what the luma check holds and what a stale read does)
            const int split = log_count("the luma check doesn't hold it"),
                      merged = log_count("the luma check holds it");
            std::printf("d3d12 multiview gate F1b held line: the check's verdict named apart, lines %d -> %s\n", split,
                        split > 0 && merged == 0 ? "PASS" : "CHECK");
            check(split > 0 && merged == 0,
                  "post: the held line names the luma check's verdict apart from stale reads");
        }
        postRecord(whole, false, true);
        mv::frame_from(g, 1.0, 0);  // (the final source: last frame's last doubled output in a display format)
        postRecord(whole, false, true);
        const std::vector<float> f1 = read_slice(r, cTex.Get(), 1);
        ID3D12Resource* fin = nullptr;
        D3D12_RESOURCE_STATES finState{};
        int imageWrong = -1;
        const uint64_t copies0 = mv::count(mv::kFinalCopies);
        if (mv::debug_image(fin, finState) && fin && fin->GetDesc().Width == areaW) {
            const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC rbd = bd;
            rbd.Width = 256 * areaH;
            ComPtr<ID3D12Resource> back;
            r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&back));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {fin, 0, finState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, areaW, areaH, 1, 256};
            D3D12_TEXTURE_COPY_LOCATION src{fin, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
            uint8_t* q = nullptr;
            back->Map(0, nullptr, reinterpret_cast<void**>(&q));
            imageWrong = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x)
                    for (int c = 0; c < 3; ++c)
                        imageWrong += close_to(q[y * 256 + x * 4 + c] / 255.0,
                                               std::clamp(f1[(y * kAtlasW + x) * 4 + c], 0.0f, 1.0f), 1.5 / 255)
                                          ? 0
                                          : 1;
            back->Unmap(0, nullptr);
        }
        std::snprintf(
            what, sizeof(what),
            "post: the focus image is slice 1 of the game's last post output, as it is (%d wrong; %llu copies)",
            imageWrong, static_cast<unsigned long long>(copies0));
        check(imageWrong == 0 && copies0 >= 1 && errors("post focus image") == 0, what);
        std::printf(
            "d3d12 multiview gate F1b post image control: last frame's doubled outputs all HDR, image %s -> %s\n",
            hdrHeld ? "held" : "shown", hdrHeld ? "FAIL as it must" : "CHECK (an HDR intermediate composed)");
        check(hdrHeld, "post: no focus image from a frame whose doubled outputs are all HDR intermediates");
        std::printf(
            "d3d12 multiview gate F1b post: eyes_wrong=%d draw_wrong=%d veil_wrong=%d dispatch_wrong=%d "
            "outside_touched=%d cut_outside_touched=%d right_eye_wrong=%d histogram_touched=%d image_wrong=%d "
            "-> %s\n",
            eyeWrong, drawWrong, veilWrong, dispatchWrong, outsideTouched, cutTouched, rightWrong, histTouched,
            imageWrong,
            eyeWrong + drawWrong + veilWrong + dispatchWrong + outsideTouched + cutTouched + rightWrong + histTouched +
                        imageWrong ==
                    0
                ? "PASS"
                : "CHECK (see the FAIL lines)");
        // ---- The final pass: the image the game submits to OpenXR (a swap chain image, not a room texture) written by
        // a full-screen draw reading the room (a tonemap with FXAA off). Traced back from the submitted image, the draw
        // is made again into a texture of ours: its focus views are the focus image (slice 1's content, sRGB-encoded as
        // the game's view writes it), the game's image as the game drew it. Control: the image not submitted. Then the
        // fallback: 30 frames without a post source compose the debug view; the final pass back takes over again.
        {
            mv::set_stages(mv::kStagePost, false);
            D3D12_RESOURCE_DESC sd = colour->GetDesc();
            sd.DepthOrArraySize = 1;
            sd.MipLevels = 1;
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            sd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            ComPtr<ID3D12Resource> sw;  // (a shared heap, as a runtime's swap chain image: never a room texture)
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_SHARED, &sd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&sw));
            static const int chainKey = 0;
            ID3D12Resource* swImages[] = {sw.Get()};
            mv::swapchain_images(&chainKey, swImages, 1);
            ComPtr<ID3D12DescriptorHeap> swHeap;
            const D3D12_DESCRIPTOR_HEAP_DESC shd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&swHeap));
            const D3D12_CPU_DESCRIPTOR_HANDLE swRtv = swHeap->GetCPUDescriptorHandleForHeapStart();
            D3D12_RENDER_TARGET_VIEW_DESC srv8{};
            srv8.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            srv8.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            r.device->CreateRenderTargetView(sw.Get(), &srv8, swRtv);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC tp = fp;
            tp.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            ComPtr<ID3D12PipelineState> tonemapPso;
            r.device->CreateGraphicsPipelineState(&tp, IID_PPV_ARGS(&tonemapPso));
            const mv::SubmittedView views[2] = {{&chainKey, 0, 0, int32_t(kEye), int32_t(kEye)},
                                                {&chainKey, int32_t(kEye), 0, int32_t(kEye), int32_t(kEye)}};
            auto tonemap = [&]() {  // the game's last pass: the room's scene colour into the submitted image
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), tonemapPso.Get());
                ID3D12DescriptorHeap* hs[] = {big.Get()};
                r.list->SetDescriptorHeaps(1, hs);
                D3D12_RESOURCE_BARRIER b3[3] = {};
                b3[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                r.list->ResourceBarrier(3, b3);
                const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
                r.list->ClearRenderTargetView(swRtv, grey, 0, nullptr);
                r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                r.list->RSSetViewports(1, &whole);
                r.list->RSSetScissorRects(1, &sc);
                r.list->SetGraphicsRootSignature(gRoot.Get());
                r.list->SetGraphicsRootDescriptorTable(0, gpuAt(100));
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                r.list->DrawInstanced(3, 1, 0, 0);
                for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                r.list->ResourceBarrier(3, b3);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            // An 8-bit texture's bytes (row pitch 512), from `state`.
            auto bytes8 = [&](ID3D12Resource* t, D3D12_RESOURCE_STATES state, UINT w, UINT h, DXGI_FORMAT f) {
                const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                D3D12_RESOURCE_DESC rbd = bd;
                rbd.Width = 512ull * h;
                ComPtr<ID3D12Resource> back;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&back));
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {t, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint.Footprint = {f, w, h, 1, 512};
                D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                std::vector<uint8_t> out(512ull * h);
                uint8_t* q = nullptr;
                back->Map(0, nullptr, reinterpret_cast<void**>(&q));
                std::memcpy(out.data(), q, out.size());
                back->Unmap(0, nullptr);
                return out;
            };
            auto srgb = [](float c) {
                const double v = std::clamp(static_cast<double>(c), 0.0, 1.0);
                return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055;
            };
            // Control first: the image not submitted as a projection view, the draw stays single.
            mv::submitted(nullptr, 0);
            const uint64_t passes0 = mv::final_passes();
            tonemap();
            const bool controlSingle = mv::final_passes() == passes0;
            std::printf("d3d12 multiview gate F1b final pass control: the image not submitted, doubled=%llu -> %s\n",
                        static_cast<unsigned long long>(mv::final_passes() - passes0),
                        controlSingle ? "FAIL as it must" : "CHECK (doubled)");
            check(controlSingle, "final pass: a draw into a swap chain image not submitted stays single");
            mv::submitted(views, 2);
            postRecord(whole, false);  // (B: the same pass into a room texture, the expected slice 0 and 1)
            const std::vector<float> fb0 = read_slice(r, bTex.Get(), 0), fb1 = read_slice(r, bTex.Get(), 1);
            tonemap();
            const bool doubled = mv::final_passes() == passes0 + 1;
            mv::frame_from(g, 1.0, 0);
            const int fromFinal = mv::post_source();
            const std::vector<uint8_t> game =
                bytes8(sw.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kAtlasW, kEye, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            int gameWrong = 0, finalWrong = -1, handed = -1;
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kAtlasW; ++x)
                    for (int c = 0; c < 3; ++c)
                        gameWrong +=
                            close_to(game[y * 512 + x * 4 + c] / 255.0, srgb(fb0[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                ? 0
                                : 1;
            ID3D12Resource* img = nullptr;
            D3D12_RESOURCE_STATES imgState{};
            const uint64_t serial0 = mv::debug_serial();
            if (mv::debug_image(img, imgState) && img && img->GetDesc().Width == areaW) {
                // (handed in the submitted image's own format: the compositor reads it as it reads the eyes)
                handed = static_cast<int>(img->GetDesc().Format);
                const std::vector<uint8_t> q = bytes8(img, imgState, areaW, areaH, img->GetDesc().Format);
                finalWrong = 0;
                for (UINT y = 0; y < areaH; ++y)
                    for (UINT x = 0; x < areaW; ++x)
                        for (int c = 0; c < 3; ++c)
                            finalWrong += close_to(q[y * 512 + x * 4 + c] / 255.0, srgb(fb1[(y * kAtlasW + x) * 4 + c]),
                                                   1.5 / 255)
                                              ? 0
                                              : 1;
            }
            const bool finalOk = doubled && fromFinal == 2 && gameWrong == 0 && finalWrong == 0 &&
                                 handed == static_cast<int>(sw->GetDesc().Format) && mv::debug_serial() >= serial0 &&
                                 errors("final pass") == 0;
            std::printf(
                "d3d12 multiview gate F1b final pass: doubled=%d source=%d game_wrong=%d image_wrong=%d of %u "
                "handed_fmt=%d -> %s\n",
                doubled ? 1 : 0, fromFinal, gameWrong, finalWrong, areaW * areaH * 3, handed,
                finalOk ? "PASS" : "CHECK (see the FAIL lines)");
            check(finalOk,
                  "final pass: the draw into the submitted image made again into our texture (the focus image its "
                  "slice-1 content, sRGB as the game's view writes it), the game's image untouched, no debug layer "
                  "error");
            // The check ([experiment] ace_multiview_check): the focus image against the eye at the box edge, read back
            // after the final pass's list ran (never a stall), judged a frame on.
            {
                mv::set_check(true);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                double cf = 0, ce = 0, ratio = 0;
                bool checkHeld = false;
                const bool read = mv::check_last(cf, ce, ratio, checkHeld);
                const bool checkOk = read && ratio >= 0.9 && ratio <= 1.1 && !checkHeld && errors("check") == 0;
                std::printf("d3d12 multiview gate F1b check: read=%d focus=%.3f eye=%.3f ratio=%.2f held=%d -> %s\n",
                            read ? 1 : 0, cf, ce, ratio, checkHeld ? 1 : 0, checkOk ? "PASS" : "CHECK (see above)");
                check(checkOk, "check: the focus image's box edge read back and matched against the eye's");
                mv::set_check(false);
            }
            // ---- focus_aa's deferred redraw through the shipped hooks. Lists recorded on two threads (A moves the
            // scene colour room as a scene list would; B is the final pass) and submitted through the hooked queue.
            // Nothing of ours is recorded into them beyond the redraw that stands (the focus image always exists);
            // our deferred list after the game's call runs the queued focus AA (a fake upscaler of the mod's writing a
            // known pattern), hands it back into slice 1 and draws the final pass again over our texture: the pattern
            // reaches the focus image. Also: work queued in an earlier call, a list reset after its capture, two
            // threads submitting on one queue, and controls (a texture no barrier set, a simultaneous-access room).
            {
                // two patterns (not atlas-sized: never rooms), cleared to known colours, then COPY_SOURCE
                D3D12_RESOURCE_DESC patDesc = colour->GetDesc();
                patDesc.Width = kAtlasW + 2;
                patDesc.DepthOrArraySize = 1;
                patDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                ComPtr<ID3D12Resource> pat[2];
                ComPtr<ID3D12DescriptorHeap> patRtv;
                const D3D12_DESCRIPTOR_HEAP_DESC prd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
                r.device->CreateDescriptorHeap(&prd, IID_PPV_ARGS(&patRtv));
                const UINT rtvInc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                const float colours[2][4] = {{0.9f, 0.1f, 0.2f, 1}, {0.1f, 0.8f, 0.9f, 1}};
                for (int i = 0; i < 2; ++i) {
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &patDesc,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&pat[i]));
                    D3D12_CPU_DESCRIPTOR_HANDLE h = patRtv->GetCPUDescriptorHandleForHeapStart();
                    h.ptr += i * rtvInc;
                    r.device->CreateRenderTargetView(pat[i].Get(), nullptr, h);
                    r.list->ClearRenderTargetView(h, colours[i], 0, nullptr);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {pat[i].Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(1, &b);
                }
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                struct Fake {
                    ID3D12Resource* pattern = nullptr;
                    int calls = 0;
                } fake;
                const auto fakeUpscale = [](void* context, const mv::FocusUpscale& u) -> bool {
                    auto* f = static_cast<Fake*>(context);
                    if (!f->pattern || !u.list || !u.output) return false;
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
                    u.list->ResourceBarrier(1, &b);
                    D3D12_TEXTURE_COPY_LOCATION to{u.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                        from{f->pattern, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    const D3D12_BOX box{0, 0, 0, u.width, u.height, 1};
                    u.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    u.list->ResourceBarrier(1, &b);
                    ++f->calls;
                    return true;
                };
                mv::set_focus_upscaler(fakeUpscale, &fake);
                mv::set_stages(mv::kStagePost | mv::kStageDlss, false);
                mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                ComPtr<ID3D12CommandAllocator> aAlloc, bAlloc;
                ComPtr<ID3D12GraphicsCommandList> aList, bList;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&aAlloc));
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&bAlloc));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, aAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&aList));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, bAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&bList));
                aList->Close();
                bList->Close();
                ID3D12Resource* extra = nullptr;  // (a control's texture in slot 102, moved by B when `extraMove`)
                bool extraMove = false;
                ID3D12Resource* jobTarget[2] = {colour.Get(), colour.Get()};  // (the jobs' hand-back targets)
                ID3D12Resource* writeAfter = nullptr;  // (a texture A copies into `writeInto` after its jobs)
                ID3D12Resource* writeInto = nullptr;   // (a room the jobs read as depth, which the final pass doesn't)
                ID3D12Resource* jobDepth = colour.Get();
                auto recordA = [&](bool queueJobs) {  // the scene colour room moved and back (a scene list's copy)
                    aAlloc->Reset();
                    aList->Reset(aAlloc.Get(), nullptr);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    aList->ResourceBarrier(1, &b);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    aList->ResourceBarrier(1, &b);
                    for (int e = 0; queueJobs && e < 2; ++e)
                        mv::queue_focus_job_for_tests(aList.Get(), e, colour.Get(), jobDepth, colour.Get(),
                                                      jobTarget[e]);
                    if (writeAfter) {  // (an input room written after the trigger, slice 0, as ACE's composite)
                        D3D12_RESOURCE_BARRIER w{};
                        w.Transition = {writeInto, 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_COPY_DEST};
                        aList->ResourceBarrier(1, &w);
                        D3D12_TEXTURE_COPY_LOCATION to{writeInto, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            from{writeAfter, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                        const D3D12_BOX box{0, 0, 0, 8, 8, 1};
                        aList->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
                        std::swap(w.Transition.StateBefore, w.Transition.StateAfter);
                        aList->ResourceBarrier(1, &w);
                    }
                    aList->Close();
                };
                // The final pass's variants (the controls): its pipeline and root signature, a root UAV, predication,
                // a blend factor; and a list C after B in the same call.
                ID3D12PipelineState* bPso = tonemapPso.Get();
                ID3D12RootSignature* bRoot = gRoot.Get();
                D3D12_GPU_VIRTUAL_ADDRESS bRootUav = 0;
                ID3D12Resource* bPredicate = nullptr;
                bool bBlendSet = false;
                const float bBlend[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                std::function<void(ID3D12GraphicsCommandList*)> recordC;
                ComPtr<ID3D12CommandAllocator> cAlloc;
                ComPtr<ID3D12GraphicsCommandList> cList;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cAlloc));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&cList));
                cList->Close();
                auto recordB = [&](bool arm) {  // the final pass into the submitted image (as tonemap above)
                    bAlloc->Reset();
                    bList->Reset(bAlloc.Get(), bPso);
                    ID3D12GraphicsCommandList* bl = bList.Get();
                    ID3D12DescriptorHeap* hs[] = {big.Get()};
                    bl->SetDescriptorHeaps(1, hs);
                    D3D12_RESOURCE_BARRIER b4[4] = {};
                    b4[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b4[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b4[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b4[3].Transition = {extra, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    const UINT nb = extraMove ? 4 : 3;
                    bl->ResourceBarrier(nb, b4);
                    for (int e = 0; arm && e < 2; ++e) {  // (the mod's observer after the game's upscaler call)
                        mv::FocusAaInputs in;
                        in.list = bl;
                        in.eye = e;
                        in.colour = in.depth = in.motion = colour.Get();
                        in.gameOutput = colour.Get();
                        mv::focus_aa_arm(in);
                    }
                    const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
                    bl->ClearRenderTargetView(swRtv, grey, 0, nullptr);
                    bl->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                    const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                    bl->RSSetViewports(1, &whole);
                    bl->RSSetScissorRects(1, &sc);
                    bl->SetGraphicsRootSignature(bRoot);
                    bl->SetGraphicsRootDescriptorTable(0, gpuAt(100));
                    if (bRootUav) bl->SetGraphicsRootUnorderedAccessView(1, bRootUav);
                    if (bBlendSet) bl->OMSetBlendFactor(bBlend);
                    bl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    if (bPredicate) bl->SetPredication(bPredicate, 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
                    bl->DrawInstanced(3, 1, 0, 0);
                    if (bPredicate) bl->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
                    for (auto& x : b4) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    bl->ResourceBarrier(nb, b4);
                    bl->Close();
                };
                auto both = [&](bool arm) {  // recorded on two threads, one call
                    std::thread ta([&] { recordA(false); });
                    std::thread tb([&] { recordB(arm); });
                    ta.join();
                    tb.join();
                    if (recordC) {
                        cAlloc->Reset();
                        cList->Reset(cAlloc.Get(), nullptr);
                        recordC(cList.Get());
                        cList->Close();
                    }
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get(), cList.Get()};
                    r.queue->ExecuteCommandLists(recordC ? 3 : 2, lists);
                    r.wait();
                };
                auto focusImage = [&]() {  // the focus image's bytes (empty: none)
                    mv::frame_from(g, 1.0, 0);
                    ID3D12Resource* img = nullptr;
                    D3D12_RESOURCE_STATES st{};
                    if (!mv::debug_image(img, st) || !img || img->GetDesc().Width != areaW)
                        return std::vector<uint8_t>{};
                    return bytes8(img, st, areaW, areaH, img->GetDesc().Format);
                };
                auto wrongVsNoAa = [&](const std::vector<uint8_t>& q) {  // pixels unlike the image without AA
                    if (q.empty()) return -1;
                    int wrong = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                wrong += close_to(q[y * 512 + x * 4 + c] / 255.0, srgb(fb1[(y * kAtlasW + x) * 4 + c]),
                                                  1.5 / 255)
                                             ? 0
                                             : 1;
                    return wrong;
                };
                auto differ = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                    if (a.empty() || b.empty()) return -1;
                    int n = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                n += std::abs(int(a[y * 512 + x * 4 + c]) - int(b[y * 512 + x * 4 + c])) > 2 ? 1 : 0;
                    return n;
                };
                const int total = static_cast<int>(areaW * areaH * 3);
                uint64_t l0 = 0, fin0 = 0, x0 = 0, l1 = 0, fin1 = 0, x1 = 0, v0 = 0, d0 = 0, v1 = 0, d1 = 0;
                // 1: no AA queued: the deferred redraw alone, the image as the in-list one made it
                mv::deferred_counts(l0, fin0, x0);
                both(false);
                mv::deferred_counts(l1, fin1, x1);
                const int plainWrong = wrongVsNoAa(focusImage());
                const bool plainOk = l1 == l0 + 1 && fin1 == fin0 + 1 && x1 == x0 && plainWrong == 0;
                // 2: the AA armed after B's "upscaler", the fake writing pattern 1, then pattern 2
                fake.pattern = pat[0].Get();
                mv::deferred_views(v0, d0);
                both(true);
                mv::deferred_views(v1, d1);
                const std::vector<uint8_t> img1 = focusImage();
                fake.pattern = pat[1].Get();
                both(true);
                const std::vector<uint8_t> img2 = focusImage();
                const int aa1 = wrongVsNoAa(img1), aa12 = differ(img1, img2);
                const bool aaOk = v1 == v0 + 2 && d1 == d0 && fake.calls >= 4 && aa1 > total / 4 && aa12 > total / 4;
