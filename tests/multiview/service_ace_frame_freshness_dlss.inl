// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. ACE's frame with focus AA, slice 1's freshness under an unseen writer and the core's half of DLSS per focus
// view.
                    // ---- As ACE's frame runs with focus AA: the scene, then the final list (the game's
                    // upscaler call armed there), submitted through the hooked queue; our deferred list after it runs
                    // the focus AA (a stub upscaler writing a known colour), puts it in the scene copy and draws the
                    // final pass again over the focus texture: the colour reaches the focus image at 1.5x and 2x.
                    // The focus textures at rest in COMMON between lists (read back from COMMON, GPU-based validation
                    // on): 0 debug layer errors. Control: no AA armed, the image is the scene's.
                    {
                        D3D12_RESOURCE_DESC pd2 = colour->GetDesc();
                        pd2.Width = 256, pd2.Height = 256, pd2.DepthOrArraySize = 1;
                        pd2.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                        ComPtr<ID3D12Resource> patTex;
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pd2,
                                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                          IID_PPV_ARGS(&patTex));
                        ComPtr<ID3D12DescriptorHeap> patHeap;
                        const D3D12_DESCRIPTOR_HEAP_DESC phd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                        r.device->CreateDescriptorHeap(&phd, IID_PPV_ARGS(&patHeap));
                        r.device->CreateRenderTargetView(patTex.Get(), nullptr,
                                                         patHeap->GetCPUDescriptorHandleForHeapStart());
                        constexpr float kAa = 0.9f;
                        {
                            r.allocator->Reset();
                            r.list->Reset(r.allocator.Get(), nullptr);
                            const float pc[4] = {kAa, 0.1f, 0.2f, 1};
                            r.list->ClearRenderTargetView(patHeap->GetCPUDescriptorHandleForHeapStart(), pc, 0,
                                                          nullptr);
                            D3D12_RESOURCE_BARRIER b{};
                            b.Transition = {patTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE};
                            r.list->ResourceBarrier(1, &b);
                            r.list->Close();
                            ID3D12CommandList* lists[] = {r.list.Get()};
                            r.queue->ExecuteCommandLists(1, lists);
                            r.wait();
                        }
                        struct Stub {
                            ID3D12Resource* pattern = nullptr;
                            int calls = 0;
                        } stub{patTex.Get(), 0};
                        const auto stubUpscale = [](void* context, const mv::FocusUpscale& u) -> bool {
                            auto* f = static_cast<Stub*>(context);
                            if (!u.list || !u.output || u.width > 256 || u.height > 256) return false;
                            D3D12_RESOURCE_BARRIER b{};
                            b.Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_COPY_DEST};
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
                        mv::set_focus_upscaler(stubUpscale, &stub);
                        mv::set_stages(mv::kStagePost | mv::kStageDlss, false);
                        mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                        const uint32_t packingWas = mv::packing_found_for_tests(0);  // (no packing pass in this frame)
                        // (the chain on, as the shipped hooks' deferred test: the AA handed back into the colour's
                        // focus views, which the final pass reads; no other post pass in this frame)
                        mv::set_post_chain(true);
                        bool arm = true;
                        int32_t armFlags = 0;          // (the game's FSR trigger's flag, below)
                        float armScale[2] = {0, 0};    // ... and its told vector scale
                        between = [&]() {  // (the game's upscaler call: the observer armed after it, both eyes)
                            for (int e = 0; arm && e < 2; ++e) {
                                mv::FocusAaInputs in;
                                in.list = r.list.Get();
                                in.eye = e;
                                in.colour = in.depth = in.motion = colour.Get();
                                in.gameOutput = colour.Get();
                                in.flags = armFlags;
                                in.motionScale[0] = armScale[0], in.motionScale[1] = armScale[1];
                                mv::focus_aa_arm(in);
                            }
                        };
                        // The image's red channel (the scene copy at TEXCOORD) against the stub's colour: pixels unlike.
                        auto notAa = [&]() {
                            ID3D12Resource* img = nullptr;
                            D3D12_RESOURCE_STATES st{};
                            if (!mv::debug_image(img, st) || !img) return -1;
                            const UINT iw = UINT(img->GetDesc().Width), ih = img->GetDesc().Height;
                            UINT pitch = 0;
                            const std::vector<uint8_t> q = bytesP(img, st, iw, ih, pitch);
                            int n = 0;
                            for (UINT y = 0; y < ih; ++y)
                                for (UINT x = 0; x < iw; ++x)
                                    n += close_to(q[y * pitch + x * 4] / 255.0, srgb(kAa), 2.5 / 255) ? 0 : 1;
                            return n;
                        };
                        int aaWrong[2] = {-9, -9};
                        UINT aaW[2] = {};
                        uint64_t dl0 = 0, df0 = 0, dx0 = 0, dl1 = 0, df1 = 0, dx1 = 0;
                        mv::deferred_counts(dl0, df0, dx0);
                        for (int k = 0; k < 2; ++k) {
                            for (int i = 0; i < 5; ++i) frame(densities[k], acePso.Get(), true);
                            aaWrong[k] = notAa();
                            uint32_t fw2 = 0, fh2 = 0;
                            mv::focus_textures_size(fw2, fh2);
                            aaW[k] = 2 * fw2;
                        }
                        mv::deferred_counts(dl1, df1, dx1);
                        // (at rest between lists: read from COMMON; GPU-based validation names any other state)
                        UINT rw = 0, rh = 0;
                        if (ID3D12Resource* ct = mv::focus_texture_of(colour.Get()))
                            (void)read_sub0(r, ct, D3D12_RESOURCE_STATE_COMMON, 16, rw, rh);
                        const int defErr = errors("focus textures: the deferred redraw");
                        arm = false;  // (control: no AA queued: the deferred list's redraw alone, the scene's image)
                        for (int i = 0; i < 2; ++i) frame(densities[1], acePso.Get(), true);
                        const int ctlNotAa = notAa();
                        // ---- FSR, the mod's upscaler's fallback, as ACE starts: its DLSS still being made (each eye's
                        // first call declined: FSR that frame, its context made), then it works: the context let go
                        // and never made again while it works; no history reset told after that; the upscaler removed:
                        // FSR made again. Its contexts only where FSR started (AMD's DLLs: SIM_QVFR_FFX_DLL_DIR).
                        {
                            struct Late {
                                ID3D12Resource* pattern = nullptr;
                                bool first[2] = {true, true}, worked[2] = {};
                                int calls = 0, declined = 0, resetsAfter = 0;
                            } late{patTex.Get()};
                            const auto lateUp = [](void* context, const mv::FocusUpscale& u) -> bool {
                                auto* f = static_cast<Late*>(context);
                                if (!u.list || !u.output || u.width > 256 || u.height > 256) return false;
                                if (f->first[u.eye & 1]) return f->first[u.eye & 1] = false, ++f->declined, false;
                                // (after its first frame: the one the context is let go in)
                                f->resetsAfter += f->worked[u.eye & 1] && u.reset ? 1 : 0;
                                f->worked[u.eye & 1] = true;
                                D3D12_RESOURCE_BARRIER b{};
                                b.Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_DEST};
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
                            mv::focus_aa_forget_for_tests();
                            bool fsrOn = false;
                            (void)mv::focus_aa_fsr_for_tests(0, fsrOn);
                            // (AMD's FSR 3.1.6 crashes in WARP itself, on a bare WARP device with no layer of ours:
                            // where FSR started on this WARP device, no frame is declined and FSR never runs here)
                            bool warpDevice = false;
                            {
                                ComPtr<IDXGIFactory4> wf;
                                ComPtr<IDXGIAdapter1> wa;
                                DXGI_ADAPTER_DESC1 ad{};
                                if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&wf))) &&
                                    SUCCEEDED(wf->EnumAdapterByLuid(r.device->GetAdapterLuid(), IID_PPV_ARGS(&wa))) &&
                                    SUCCEEDED(wa->GetDesc1(&ad)))
                                    warpDevice = (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
                            }
                            const bool fsrSteps = !(fsrOn && warpDevice);
                            if (!fsrSteps) late.first[0] = late.first[1] = false;
                            mv::set_focus_upscaler(lateUp, &late);
                            arm = true;
                            frame(densities[1], acePso.Get(), true);  // (declined: FSR, where it started)
                            const int liveFirst =
                                mv::focus_aa_fsr_for_tests(0, fsrOn) + mv::focus_aa_fsr_for_tests(1, fsrOn);
                            int liveWorking = 0;
                            for (int i = 0; i < 6; ++i) {
                                frame(densities[1], acePso.Get(), true);
                                liveWorking += mv::focus_aa_fsr_for_tests(0, fsrOn) + mv::focus_aa_fsr_for_tests(1, fsrOn);
                            }
                            const int lateWrong = notAa();
                            {  // The game's upscaler changed (focus_aa_restart): the rule and both histories start over.
                                // Control first, the rule before on the same view: no restart, the mod's upscaler
                                // declining a frame: its "worked" stays (no FSR in its place).
                                const auto decline = [](void*, const mv::FocusUpscale&) -> bool { return false; };
                                mv::set_focus_upscaler(decline, nullptr);
                                frame(densities[1], acePso.Get(), true);
                                bool histBefore[2] = {}, histAfter[2] = {};
                                const bool workedBefore = mv::focus_aa_mod_worked_for_tests(0, histBefore[0]) &&
                                                          mv::focus_aa_mod_worked_for_tests(1, histBefore[1]);
                                mv::focus_aa_restart();
                                const bool workedAfter = mv::focus_aa_mod_worked_for_tests(0, histAfter[0]) ||
                                                         mv::focus_aa_mod_worked_for_tests(1, histAfter[1]);
                                const bool restarted = !workedAfter && !histAfter[0] && !histAfter[1];
                                std::printf(
                                    "d3d12 multiview gate focus aa restart (service): after the restart the mod's "
                                    "upscaler worked=%d, histories %d,%d -> %s\n",
                                    workedAfter ? 1 : 0, histAfter[0] ? 1 : 0, histAfter[1] ? 1 : 0,
                                    restarted ? "PASS" : "CHECK");
                                std::printf(
                                    "d3d12 multiview gate focus aa restart (service) control: the rule before, a "
                                    "declined frame without the restart: worked stays=%d (histories %d,%d) -> %s\n",
                                    workedBefore ? 1 : 0, histBefore[0] ? 1 : 0, histBefore[1] ? 1 : 0,
                                    workedBefore ? "FAIL as it must" : "CHECK");
                                check(restarted && workedBefore,
                                      "focus aa restart: the no-FSR-after-the-mod rule and both histories start over");
                                mv::set_focus_upscaler(lateUp, &late);
                                late.worked[0] = late.worked[1] = false;  // (its reset told after a restart: due)
                                frame(densities[1], acePso.Get(), true);  // (the mod's upscaler works again)
                            }
                            mv::set_focus_upscaler(nullptr, nullptr);  // (FSR wanted again: made again)
                            if (fsrSteps) frame(densities[1], acePso.Get(), true);
                            const int liveRemoved =
                                mv::focus_aa_fsr_for_tests(0, fsrOn) + mv::focus_aa_fsr_for_tests(1, fsrOn);
                            arm = false;
                            mv::set_focus_upscaler(stubUpscale, &stub);
                            const bool letGo = late.declined == (fsrSteps ? 2 : 0) && late.calls >= 6 &&
                                               liveWorking == 0 && late.resetsAfter == 0 && lateWrong == 0 &&
                                               (fsrOn && fsrSteps ? liveFirst == 2 && liveRemoved == 2
                                                                  : liveFirst + liveRemoved == 0);
                            std::printf(
                                "d3d12 multiview gate focus aa fsr let go (service): FSR %s; declined=%d first_frame_"
                                "contexts=%d upscaler_calls=%d contexts_while_it_works=%d resets_told_after=%d "
                                "not_aa=%d contexts_once_removed=%d -> %s\n",
                                !fsrOn       ? "not started here (no AMD DLLs: the contexts' part not run)"
                                : fsrSteps ? "started"
                                           : "started, but this is WARP, where AMD's FSR crashes: the contexts' part "
                                             "not run",
                                late.declined, liveFirst, late.calls, liveWorking, late.resetsAfter, lateWrong,
                                liveRemoved, letGo ? "PASS" : "CHECK (see the numbers)");
                            check(letGo,
                                  "focus aa fsr: the context let go once the mod's upscaler works, no history reset "
                                  "after, made again when the upscaler is removed");
                            // A device change while running (aa_reset_for): the eyes' textures go into the grave
                            // and leave it kGraveFrames on, then let go (our own reference the last). Control: the
                            // rule before (ComPtr's own &): the texture let go at once, the grave given nothing.
                            {
                                std::vector<ID3D12Resource*> made;
                                mv::focus_aa_textures_for_tests(made);
                                for (ID3D12Resource* tex : made) tex->AddRef();
                                int other = 0;  // (another device's address: only compared, never used)
                                mv::focus_aa_device_change_for_tests(reinterpret_cast<ID3D12Device*>(&other));
                                mv::focus_aa_device_change_for_tests(r.device.Get());  // (back: made again at use)
                                int buried = 0;
                                for (ID3D12Resource* tex : made) buried += mv::grave_holds_for_tests(tex) ? 1 : 0;
                                for (int i = 0; i < 18; ++i) frame(densities[1], acePso.Get(), true);
                                int stillBuried = 0, lastRef = 0;
                                for (ID3D12Resource* tex : made) {
                                    stillBuried += mv::grave_holds_for_tests(tex) ? 1 : 0;
                                    lastRef += tex->Release() == 0 ? 1 : 0;  // (ours the last: let go by the grave)
                                }
                                const int n = static_cast<int>(made.size());
                                const bool graveOk = n > 0 && buried == n && stillBuried == 0 && lastRef == n;
                                std::printf(
                                    "d3d12 multiview gate focus aa device change (service): textures %d, into the "
                                    "grave %d, still there %d frames on %d, let go after %d -> %s\n",
                                    n, buried, 18, stillBuried, lastRef, graveOk ? "PASS" : "CHECK");
                                check(graveOk, "focus aa: a device change buries the eyes' textures, let go after "
                                               "the grave's frames");
                                ComPtr<ID3D12Resource> old;  // (the rule before, on a texture of the test's own)
                                const D3D12_HEAP_PROPERTIES oldHeap{D3D12_HEAP_TYPE_DEFAULT};
                                const D3D12_RESOURCE_DESC oldDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1,
                                                                  DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                                                                  D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                                                  D3D12_RESOURCE_FLAG_NONE};
                                r.device->CreateCommittedResource(&oldHeap, D3D12_HEAP_FLAG_NONE, &oldDesc,
                                                                  D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                  IID_PPV_ARGS(&old));
                                const bool hadOld = old != nullptr;
                                ComPtr<ID3D12Resource>* const viaAmp[] = {&old};  // (WRL's &: releases it at once)
                                const bool emptied = hadOld && !*viaAmp[0];
                                std::printf(
                                    "d3d12 multiview gate focus aa device change control: ComPtr's own & on a held "
                                    "texture leaves it empty %d (nothing to bury) -> %s\n",
                                    emptied ? 1 : 0, emptied ? "FAIL as it must" : "CHECK");
                                check(emptied, "focus aa: the control: ComPtr's own & lets the texture go at once");
                            }
                        }
                        // ---- The game's own FSR as the trigger (kFocusAaGameFsr): the vectors the mod's upscaler
                        // gets are scaled by the scale told at the trigger, not the start's. A probe upscaler copies
                        // its vectors out; the same frame armed plainly is the control (the rule before).
                        {
                            struct Probe {
                                ComPtr<ID3D12Resource> rb;
                                UINT w = 0, h = 0;
                                int calls = 0;
                            } probe;
                            const D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK};
                            const D3D12_RESOURCE_DESC rbDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024ull * 256, 1, 1, 1,
                                                             DXGI_FORMAT_UNKNOWN, {1, 0},
                                                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
                            r.device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                              IID_PPV_ARGS(&probe.rb));
                            const auto probeUp = [](void* context, const mv::FocusUpscale& u) -> bool {
                                auto* p = static_cast<Probe*>(context);
                                if (!p->rb || !u.list || !u.motion || u.width > 256 || u.height > 256) return false;
                                D3D12_RESOURCE_BARRIER b{};
                                b.Transition = {u.motion, 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE};
                                u.list->ResourceBarrier(1, &b);
                                D3D12_TEXTURE_COPY_LOCATION to{p->rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                                to.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, u.width, u.height, 1, 1024};
                                D3D12_TEXTURE_COPY_LOCATION from{u.motion, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                                u.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                                u.list->ResourceBarrier(1, &b);
                                p->w = u.width, p->h = u.height, ++p->calls;
                                return false;  // (declined: only its inputs read)
                            };
                            const auto half = [](uint16_t v) {
                                const uint32_t sign = (v >> 15) & 1, e = (v >> 10) & 31, m = v & 1023;
                                const float f = e == 0 ? m / 1024.0f / 16384.0f
                                                       : (1.0f + m / 1024.0f) * std::ldexp(1.0f, int(e) - 15);
                                return sign ? -f : f;
                            };
                            const auto meanX = [&]() {
                                r.wait();
                                double sum = 0;
                                int n = 0;
                                void* data = nullptr;
                                const D3D12_RANGE all{0, 1024ull * 256};
                                if (!probe.w || FAILED(probe.rb->Map(0, &all, &data))) return 0.0;
                                for (UINT y = 0; y < probe.h; ++y)
                                    for (UINT x = 0; x < probe.w; ++x) {
                                        const auto* px = static_cast<const uint16_t*>(data) + (y * 1024 + x * 4) / 2;
                                        sum += std::fabs(half(px[0])), ++n;
                                    }
                                const D3D12_RANGE none{0, 0};
                                probe.rb->Unmap(0, &none);
                                return n ? sum / n : 0.0;
                            };
                            mv::set_focus_upscaler(probeUp, &probe);
                            arm = true;
                            armFlags = 0, armScale[0] = armScale[1] = 0;  // (the rule before: the start's scale, 1)
                            for (int i = 0; i < 2; ++i) frame(densities[1], acePso.Get(), true);
                            const double plain = meanX();
                            armFlags = mv::kFocusAaGameFsr, armScale[0] = armScale[1] = 4.0f;
                            for (int i = 0; i < 2; ++i) frame(densities[1], acePso.Get(), true);
                            const double told = meanX();
                            armFlags = 0, armScale[0] = armScale[1] = 0;
                            arm = false;
                            const double ratio = plain > 1e-4 ? told / plain : 0.0;
                            const bool swapped = probe.calls >= 4 && plain > 1e-4 && std::fabs(ratio - 4.0) < 0.05;
                            std::printf(
                                "d3d12 multiview gate focus aa game fsr scale (service): the mod's upscaler got "
                                "vectors |x| mean %.4f armed plainly, %.4f with the game's FSR trigger told x4: ratio "
                                "%.3f (calls %d) -> %s\n",
                                plain, told, ratio, probe.calls, swapped ? "PASS" : "CHECK");
                            std::printf(
                                "d3d12 multiview gate focus aa game fsr scale (service) control: the rule before (the "
                                "start's scale) on the same frames gives ratio 1: %.3f vs %.3f -> %s\n",
                                plain, told, std::fabs(ratio - 1.0) > 0.5 ? "FAIL as it must" : "CHECK");
                            check(swapped, "focus aa game fsr: the told vector scale used, not the start's");
                        }
                        between = nullptr;
                        mv::set_focus_upscaler(nullptr, nullptr);
                        mv::set_focus_aa_for_tests(false, 0);
                        mv::packing_found_for_tests(packingWas);
                        mv::set_post_chain(false);
                        mv::set_stages(mv::kStagePost, false);
                        const bool defOk = aaWrong[0] == 0 && aaWrong[1] == 0 && aaW[0] == 192 && aaW[1] == 256 &&
                                           stub.calls >= 4 && df1 > df0 && rw == aaW[1] && defErr == 0;
                        std::printf(
                            "d3d12 multiview gate focus-textures deferred: 1.5x %u wide not_aa=%d, 2x %u wide "
                            "not_aa=%d, "
                            "stub calls=%d, deferred lists=%llu finals=%llu refused=%llu, at rest in COMMON %ux%u, "
                            "errors=%d -> %s\n",
                            aaW[0], aaWrong[0], aaW[1], aaWrong[1], stub.calls,
                            static_cast<unsigned long long>(dl1 - dl0), static_cast<unsigned long long>(df1 - df0),
                            static_cast<unsigned long long>(dx1 - dx0), rw, rh, defErr,
                            defOk ? "PASS" : "CHECK (see the numbers)");
                        std::printf(
                            "d3d12 multiview gate focus-textures deferred control: no AA armed, not_aa=%d -> %s\n",
                            ctlNotAa, ctlNotAa > 0 ? "FAIL as it must" : "CHECK (the stub's colour without AA)");
                        check(defOk && ctlNotAa > 0,
                              "focus textures: focus AA in our deferred list (a stub upscaler) reaches the focus image "
                              "through the final pass drawn again over the focus texture; the textures at rest in "
                              "COMMON, 0 debug errors");
                    }
                    mv::set_focus_textures(false);
                    mv::focus_textures_settle_ms(500);
                    mv::frame_from(g, 1.0, 0);
                    mv::frame_from(g, 1.0, 0);
                }
                mv::set_post_chain(true);
                tonemap();
                mv::frame_from(g, 1.0, 0);
            }
            mv::submitted(nullptr, 0);
            mv::swapchain_gone(&chainKey);
            mv::set_stages(mv::kStagePost, true);
        }
        // ---- Slice 1's freshness: C written on slice 0 by an unseen writer (an indirect dispatch: its writes aren't
        // enumerated) with the scene colour made readable as its window opened; the doubled pass that reads C (C into
        // D) finds C's slice 1 stale and fills it from the scene colour's slice 1 first (a copy). Control: the same
        // with no input made readable as the window opened: not filled, the focus image held.
        {
            mv::set_stages(mv::kStagePost, false);
            ComPtr<ID3D12CommandSignature> sig;
            const D3D12_INDIRECT_ARGUMENT_DESC arg{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
            const D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &arg, 0};
            r.device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&sig));
            D3D12_RESOURCE_DESC ad = bd;
            ad.Width = 256;
            ComPtr<ID3D12Resource> args;
            r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ad, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&args));
            {
                D3D12_DISPATCH_ARGUMENTS* a = nullptr;
                args->Map(0, nullptr, reinterpret_cast<void**>(&a));
                *a = {kAtlasW / 8, kEye / 8, 1};
                args->Unmap(0, nullptr);
            }
            // withInput: the scene colour made readable in the barrier that opens C's write window.
            auto unseenThenRead = [&](bool withInput) {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                ID3D12DescriptorHeap* hs[] = {big.Get()};
                r.list->SetDescriptorHeaps(1, hs);
                D3D12_RESOURCE_BARRIER open[3] = {};  // (the scene colour first: of B's format too, the first wins)
                open[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                open[1].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                open[2].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                if (withInput) {
                    r.list->ResourceBarrier(3, open);
                } else {
                    r.list->ResourceBarrier(2, open);  // (the inputs readable first, on their own)
                    r.list->ResourceBarrier(1, &open[2]);
                }
                r.list->SetPipelineState(csPso2.Get());  // (B into C, through an indirect dispatch: unseen)
                r.list->SetComputeRootSignature(cRoot.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(200));
                r.list->ExecuteIndirect(sig.Get(), 1, args.Get(), 0, nullptr, 0);
                D3D12_RESOURCE_BARRIER fb[2] = {};
                fb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                r.list->ResourceBarrier(2, fb);
                r.list->SetPipelineState(finalPso.Get());  // (C into D: doubled, it reads C)
                r.list->SetComputeRootSignature(cRoot.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(500));
                r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                D3D12_RESOURCE_BARRIER back[4] = {};
                back[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET};
                back[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET};
                back[2] = open[0];
                back[3] = open[1];
                for (int k = 2; k < 4; ++k) std::swap(back[k].Transition.StateBefore, back[k].Transition.StateAfter);
                r.list->ResourceBarrier(4, back);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            auto sameAsScene = [&]() {  // C's slice 1 against the scene colour's (the fill's copy), in the focus area
                const std::vector<float> c1 = read_slice(r, cTex.Get(), 1), s1 = read_slice(r, colour.Get(), 1);
                int wrong = 0;
                for (UINT y = 0; y < used.focusH; ++y)
                    for (UINT x = 0; x < 2 * used.focusW; ++x)
                        for (int c = 0; c < 4; ++c)
                            wrong += c1[(y * kAtlasW + x) * 4 + c] == s1[(y * kAtlasW + x) * 4 + c] ? 0 : 1;
                return wrong;
            };
            // Control first: no input as the window opened (C's slice 1 as the last doubled pass left it).
            record(true);
            mv::frame_from(g, 1.0, 0);
            const uint64_t held0 = mv::count(mv::kPostHeld);
            unseenThenRead(false);
            mv::frame_from(g, 1.0, 0);
            const int ctlWrong = sameAsScene();
            const bool ctlHeld = mv::count(mv::kPostHeld) > held0;
            std::printf(
                "d3d12 multiview gate F1b freshness fill control: no input as the window opened, slice 1 differs in "
                "%d, held=%d (%llu frames) -> %s\n",
                ctlWrong, ctlHeld ? 1 : 0, static_cast<unsigned long long>(mv::count(mv::kPostHeld) - held0),
                ctlWrong && ctlHeld ? "FAIL as it must" : "CHECK (filled without lineage)");
            record(true);
            mv::frame_from(g, 1.0, 0);
            unseenThenRead(true);
            mv::frame_from(g, 1.0, 0);
            const int wrong = sameAsScene();
            const bool ok = wrong == 0 && ctlWrong && ctlHeld && errors("freshness fill") == 0;
            std::printf("d3d12 multiview gate F1b freshness fill: slice1_wrong=%d of %u -> %s\n", wrong,
                        2 * used.focusW * used.focusH * 4, ok ? "PASS" : "CHECK (see the FAIL lines)");
            check(ok,
                  "freshness: a slice 1 left stale by an unseen writer is filled from the input made readable as its "
                  "window opened, before the doubled pass reads it; without one the focus image is held");
            mv::set_stages(mv::kStagePost, true);
        }
        // ---- F1b stage 3 (DLSS per focus view): the core's half (NGX doesn't run on WARP: the mod's evaluation isn't
        // here). An upscaler input traced to its room texture (itself, copied from it); our focus output handed back
        // into slice 1 now (the game's output a room texture), after the game copies its output into one, and after
        // a full-screen pass reads it and writes one. The focus shift moves slice 1's coverage by its pixels.
        {
            mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
            const UINT fw = used.focusW, fh = used.focusH;
            // upscaled: a focus view's upscaled image, 0.75 everywhere; the game's per-view output (not a room texture).
            ComPtr<ID3D12Resource> upscaled, perView;
            D3D12_RESOURCE_DESC od = colour->GetDesc();
            od.Width = fw;
            od.Height = fh;
            od.Flags = D3D12_RESOURCE_FLAG_NONE;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&upscaled));
            od.Width = kEye;
            od.Height = kEye;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&perView));
            {
                float* q = nullptr;
                up2->Map(0, nullptr, reinterpret_cast<void**>(&q));
                for (UINT i = 0; i < 256 * fh / 4; ++i) q[i] = 0.75f;  // (rows of 256 bytes: 16 texels)
                up2->Unmap(0, nullptr);
            }
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            for (UINT x0 = 0; x0 < fw; x0 += 16) {  // (the upload's rows hold 16 texels: the image in strips)
                D3D12_TEXTURE_COPY_LOCATION to{upscaled.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                    from{up2.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                from.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, std::min(16u, fw - x0), fh, 1, 256};
                r.list->CopyTextureRegion(&to, x0, 0, 0, &from, nullptr);
            }
            D3D12_RESOURCE_BARRIER ob{};
            ob.Transition = {upscaled.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &ob);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            // focus_source: the room colour itself; the per-view texture once copied from it; a texture of a format
            // several room textures share and no lineage: none.
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER cb[2] = {};
            cb[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, cb);
            D3D12_TEXTURE_COPY_LOCATION to{perView.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            const D3D12_BOX left{0, 0, 0, kEye, kEye, 1};
            r.list->CopyTextureRegion(&to, 0, 0, 0, &from, &left);
            mv::FocusSource itself, copied, none;
            const bool srcItself = mv::focus_source(r.list.Get(), colour.Get(), itself) && itself.how == 1 &&
                                   itself.subresource == 1 && itself.rect[1][0] == fw && itself.rect[1][2] == fw &&
                                   itself.state == D3D12_RESOURCE_STATE_COPY_SOURCE &&
                                   close_to(itself.density[0], fw / (kEye * g.box), 1e-4);
            const bool srcCopied =
                mv::focus_source(r.list.Get(), perView.Get(), copied) && copied.how == 2 && copied.room == colour.Get();
            const bool srcNone = !mv::focus_source(r.list.Get(), veilTex.Get(), none);
            std::swap(cb[0].Transition.StateBefore, cb[0].Transition.StateAfter);
            r.list->ResourceBarrier(1, cb);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            check(srcItself && srcCopied && srcNone && errors("dlss sources") == 0,
                  "dlss: upscaler inputs traced (the room texture itself with its state in the list; a copy of it); "
                  "a texture with no lineage and no single room of its format: none");
            // Hand-backs: into cTex (a room texture, its slice 1 cleared to -3 by postRecord's clear) now; then a copy
            // of the game's per-view output into bTex; then a full-screen pass that reads it and writes bTex.
            auto rect_is = [&](const std::vector<float>& px, int eye, float v) {
                int wrong = 0;
                for (UINT y = 0; y < fh; ++y)
                    for (UINT x = eye * fw; x < (eye + 1) * fw; ++x) wrong += px[(y * kAtlasW + x) * 4] == v ? 0 : 1;
                return wrong;
            };
            const uint64_t hands0 = mv::count(mv::kHandBacks);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            const float clearC[4] = {-3, -3, -3, -3}, clearB[4] = {-2, -2, -2, -2};
            r.list->ClearRenderTargetView(cRtv, clearC, 0, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            cb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(1, cb);
            const int now =
                mv::focus_hand_back(r.list.Get(), cTex.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            const int later =
                mv::focus_hand_back(r.list.Get(), perView.Get(), 0, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            std::swap(cb[0].Transition.StateBefore, cb[0].Transition.StateAfter);
            cb[1].Transition = {perView.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(2, cb);
            D3D12_RESOURCE_BARRIER bb{};
            bb.Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_COPY_DEST};
            r.list->ResourceBarrier(1, &bb);
            D3D12_TEXTURE_COPY_LOCATION intoB{bTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                fromView{perView.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            r.list->CopyTextureRegion(&intoB, 0, 0, 0, &fromView, nullptr);  // (the game composing its eye's output)
            std::swap(bb.Transition.StateBefore, bb.Transition.StateAfter);
            r.list->ResourceBarrier(1, &bb);
            std::swap(cb[1].Transition.StateBefore, cb[1].Transition.StateAfter);
            r.list->ResourceBarrier(1, &cb[1]);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const std::vector<float> c1h = read_slice(r, cTex.Get(), 1), b1h = read_slice(r, bTex.Get(), 1),
                                     b0h = read_slice(r, bTex.Get(), 0);
            const int nowWrong = rect_is(c1h, 1, 0.75f) + rect_is(c1h, 0, -3.0f);
            const int copyWrong = rect_is(b1h, 0, 0.75f) + rect_is(b1h, 1, -2.0f);
            const bool b0Kept = b0h[0] != 0.75f;  // (slice 0 holds the game's copy, never upscaled)
            // The pass trigger: the game's composite reads the per-view output (table at 400) and writes bTex.
            r.device->CreateShaderResourceView(perView.Get(), &sv2, cpuAt(stage.Get(), 6));
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 400), cpuAt(stage.Get(), 6),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 401));
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 402), cpuAt(stage.Get(), 2),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), postPso.Get());
            const int laterPass =
                mv::focus_hand_back(r.list.Get(), perView.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            D3D12_RESOURCE_BARRIER pb[3] = {};
            pb[0].Transition = {perView.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            pb[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            pb[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(3, pb);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            r.list->RSSetViewports(1, &whole);
            const D3D12_RECT wholeRect{0, 0, LONG(kAtlasW), LONG(kEye)};
            r.list->RSSetScissorRects(1, &wholeRect);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(400));
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            for (auto& x : pb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(3, pb);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const int passWrong = rect_is(read_slice(r, bTex.Get(), 1), 1, 0.75f);
            const uint64_t hands = mv::count(mv::kHandBacks) - hands0;
            std::snprintf(what, sizeof(what),
                          "dlss: focus outputs handed back into slice 1 (now %d wrong; after the game's copy %d wrong; "
                          "after its composite pass %d wrong; %llu in all), slice 0 left the game's",
                          nowWrong, copyWrong, passWrong, static_cast<unsigned long long>(hands));
            const bool handsOk = now == 1 && later == 2 && laterPass == 2 && nowWrong == 0 && copyWrong == 0 &&
                                 passWrong == 0 && b0Kept && hands == 3;
            check(handsOk && errors("dlss hand-backs") == 0, what);
