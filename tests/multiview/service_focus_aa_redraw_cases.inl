// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. focus_aa's deferred redraw cases (frame generation inputs, eye copies, depth stencils, queued work, threads)
// and the second review's checks.
                // 2b: frame generation's inputs (the mod's start framegen=1): the deferred list copies focus_aa's
                // vectors and depth of each focus view into the provider's ring right after it ran, the trigger the
                // eyes' upscaler inputs; both handed fresh with the focus image of their frame, once. Control: the
                // provider off copies nothing (what today's core does).
                {
                    const mv::FramegenCounts fc0 = mv::framegen_counts();
                    mv::set_framegen_for_tests(true);
                    fake.pattern = pat[0].Get();
                    both(true);
                    (void)focusImage();
                    const mv::FramegenCounts fc1 = mv::framegen_counts();
                    mv::FramegenView f2, f3, e0, again2;
                    const bool got2 = mv::framegen_view(2, f2), got3 = mv::framegen_view(3, f3);
                    const bool gotE = mv::framegen_view(0, e0);
                    const bool gotAgain = mv::framegen_view(2, again2);
                    const DXGI_FORMAT vf = f2.motion ? f2.motion->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
                    const bool focusOk = fc1.focusCopies == fc0.focusCopies + 2 && got2 && got3 && f2.fresh &&
                                         f3.fresh && f2.width == used.focusW && f2.height == used.focusH &&
                                         vf == DXGI_FORMAT_R16G16_FLOAT && f2.motion != f3.motion && gotAgain &&
                                         !again2.fresh;
                    const bool eyeOk =
                        fc1.eyeCopies == fc0.eyeCopies + 2 && gotE && e0.fresh && e0.width == kAtlasW / 2;
                    std::printf(
                        "ace gate p1-focus-copies: focus copies +%llu (view 2 %ux%u fmt %d fresh=%d, view 3 "
                        "fresh=%d, again fresh=%d); eye copies +%llu (view 0 %ux%u fresh=%d); image frame %llu "
                        "-> %s\n",
                        static_cast<unsigned long long>(fc1.focusCopies - fc0.focusCopies), f2.width, f2.height,
                        static_cast<int>(vf), f2.fresh ? 1 : 0, f3.fresh ? 1 : 0, again2.fresh ? 1 : 0,
                        static_cast<unsigned long long>(fc1.eyeCopies - fc0.eyeCopies), e0.width, e0.height,
                        e0.fresh ? 1 : 0, static_cast<unsigned long long>(mv::framegen_image_frame()),
                        focusOk && eyeOk ? "PASS" : "CHECK (see the framegen lines in the log)");
                    check(focusOk,
                          "framegen: the deferred list copied both focus views' vectors (RG16F, focus size) "
                          "and depth, handed fresh once with their frame's focus image");
                    check(eyeOk, "framegen: the eyes' upscaler inputs copied at the trigger, handed fresh");
                    mv::set_framegen_for_tests(false);
                    const mv::FramegenCounts fc2 = mv::framegen_counts();
                    both(true);
                    (void)focusImage();
                    const mv::FramegenCounts fc3 = mv::framegen_counts();
                    const bool copiedOff = fc3.focusCopies != fc2.focusCopies || fc3.eyeCopies != fc2.eyeCopies;
                    mv::FramegenView off;
                    const bool handedOff = mv::framegen_view(2, off);
                    std::printf(
                        "ace gate p1-focus-copies control: provider off: copies +%llu, a view handed=%d -> %s\n",
                        static_cast<unsigned long long>(fc3.focusCopies - fc2.focusCopies), handedOff ? 1 : 0,
                        copiedOff || handedOff ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
                    check(!copiedOff && !handedOff, "framegen control: off, nothing copied or handed (today's core)");
                    // 2c: the eye copies' contents and states on our own textures, through focus_aa_arm as a mod's
                    // observer calls it (eye 1): the right region and base, the upscaler's size; the source's state
                    // put back (a barrier from it after, the debug layer clean); a depth-stencil depth (D32, D16)
                    // through the stage; a reactive mask; a state the list didn't set refused.
                    mv::set_framegen_for_tests(true);
                    const UINT tw = kAtlasW, th = kEye;
                    ComPtr<ID3D12Resource> mot =
                        make_filled(r, DXGI_FORMAT_R32G32_FLOAT, tw, th, 8, [](UINT x, UINT y, uint8_t* t) {
                            const float v[2] = {float(x), float(y + 1000)};
                            std::memcpy(t, v, 8);
                        });
                    ComPtr<ID3D12Resource> dep =
                        make_filled(r, DXGI_FORMAT_R32_FLOAT, tw, th, 4, [](UINT x, UINT y, uint8_t* t) {
                            const float v = float(x) * 0.001f + float(y);
                            std::memcpy(t, &v, 4);
                        });
                    ComPtr<ID3D12Resource> rea =
                        make_filled(r, DXGI_FORMAT_R8_UNORM, tw, th, 1,
                                    [](UINT x, UINT y, uint8_t* t) { *t = static_cast<uint8_t>((x * 3 + y) & 0xff); });
                    const auto armOn = [&](ID3D12Resource* depth, D3D12_RESOURCE_STATES depthWas,
                                           D3D12_RESOURCE_STATES depthAs, ID3D12Resource* reactive, bool bases,
                                           bool setStates, D3D12_RESOURCE_STATES motionWas) {
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        D3D12_RESOURCE_BARRIER b[3] = {};
                        UINT nb = 0;
                        if (setStates) {
                            b[nb++].Transition = {mot.Get(), 0, motionWas,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                            b[nb++].Transition = {depth, 0, depthWas, depthAs};
                            if (reactive)
                                b[nb++].Transition = {reactive, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(nb, b);
                        }
                        mv::FocusAaInputs in;
                        in.list = r.list.Get();
                        in.eye = 1;
                        in.colour = in.motion = mot.Get();
                        in.depth = depth;
                        in.gameOutput = mot.Get();
                        in.reactive = reactive;
                        in.reactiveBits = 0xff;
                        if (bases) {
                            for (auto& base : in.inputBase) base[0] = kEye, base[1] = 0;
                            in.basesGiven = true;
                            in.inputSize[0] = 48, in.inputSize[1] = 40;
                            in.sizeGiven = true;
                        }
                        mv::focus_aa_arm(in);
                        if (setStates) {  // (from the states set above: our copies must have put them back)
                            for (UINT i = 0; i < nb; ++i)
                                b[i].Transition = {b[i].Transition.pResource, 0, b[i].Transition.StateAfter,
                                                   D3D12_RESOURCE_STATE_COPY_SOURCE};
                            r.list->ResourceBarrier(nb, b);
                        }
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    };
                    (void)errors("framegen contents before");
                    const mv::FramegenCounts k0 = mv::framegen_counts();
                    armOn(dep.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                          rea.Get(), true, true, D3D12_RESOURCE_STATE_COPY_DEST);
                    const int errA = errors("framegen contents");
                    const mv::FramegenCounts k1 = mv::framegen_counts();
                    mv::FramegenView ea;
                    const bool gotA = mv::framegen_entry_for_tests(1, ea);
                    int wrongM = -1, wrongD = -1, wrongR = -1;
                    UINT rw = 0, rh = 0;
                    if (gotA && ea.motion && ea.depth && ea.reactive) {
                        const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        const std::vector<uint8_t> m = read_sub0(r, ea.motion, rest, 8, rw, rh);
                        const std::vector<uint8_t> d = read_sub0(r, ea.depth, rest, 4, rw, rh);
                        const std::vector<uint8_t> q = read_sub0(r, ea.reactive, rest, 1, rw, rh);
                        wrongM = wrongD = wrongR = 0;
                        for (UINT y = 0; y < rh; ++y)
                            for (UINT x = 0; x < rw; ++x) {
                                float mv2[2], fgDv;
                                std::memcpy(mv2, &m[(size_t(y) * rw + x) * 8], 8);
                                std::memcpy(&fgDv, &d[(size_t(y) * rw + x) * 4], 4);
                                const UINT sx = x + kEye;
                                wrongM += mv2[0] == float(sx) && mv2[1] == float(y + 1000) ? 0 : 1;
                                wrongD += fgDv == float(sx) * 0.001f + float(y) ? 0 : 1;
                                wrongR += q[size_t(y) * rw + x] == static_cast<uint8_t>((sx * 3 + y) & 0xff) ? 0 : 1;
                            }
                    }
                    const bool contentsOk = gotA && k1.eyeCopies == k0.eyeCopies + 1 && rw == 48 && rh == 40 &&
                                            wrongM == 0 && wrongD == 0 && wrongR == 0 && ea.reactiveBits == 0xff &&
                                            errA == 0;
                    std::printf(
                        "ace gate p1-eye-contents: eye 1 base 64,0 size %ux%u; wrong vectors=%d depth=%d "
                        "reactive=%d (bits 0x%x); source states put back, debug errors=%d -> %s\n",
                        rw, rh, wrongM, wrongD, wrongR, static_cast<unsigned>(ea.reactiveBits), errA,
                        contentsOk ? "PASS" : "CHECK (a region, base, size or state wrong)");
                    check(contentsOk,
                          "framegen: eye 1's vectors, depth and reactive mask copied from its base at the "
                          "upscaler's size, the sources' states put back (debug layer clean)");
                    // Depth-stencil depths (rooms: atlas-sized), cleared to 0.25: through the stage, D32 and D16.
                    ComPtr<ID3D12DescriptorHeap> fgDsvHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC dhd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
                    r.device->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&fgDsvHeap));
                    const auto dsDepth = [&](DXGI_FORMAT f) {
                        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                        const D3D12_RESOURCE_DESC dd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                                     0,
                                                     tw,
                                                     th,
                                                     1,
                                                     1,
                                                     f,
                                                     {1, 0},
                                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                                     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
                        D3D12_CLEAR_VALUE cv{};
                        cv.Format = f;
                        cv.DepthStencil.Depth = 0.25f;
                        ComPtr<ID3D12Resource> t;
                        r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd,
                                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&t));
                        if (!t) return t;
                        D3D12_DEPTH_STENCIL_VIEW_DESC fgDv{};
                        fgDv.Format = f;
                        fgDv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                        r.device->CreateDepthStencilView(t.Get(), &fgDv,
                                                         fgDsvHeap->GetCPUDescriptorHandleForHeapStart());
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        r.list->ClearDepthStencilView(fgDsvHeap->GetCPUDescriptorHandleForHeapStart(),
                                                      D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                        return t;
                    };
                    const auto stagedCase = [&](DXGI_FORMAT f, UINT bpp, int& wrong, bool& copied, int& errs) {
                        ComPtr<ID3D12Resource> ds = dsDepth(f);
                        wrong = -1, copied = false, errs = -1;
                        if (!ds) return;
                        const mv::FramegenCounts c0 = mv::framegen_counts();
                        armOn(ds.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_READ, nullptr,
                              false, true, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        errs = errors(f == DXGI_FORMAT_D16_UNORM ? "framegen D16 staged" : "framegen D32 staged");
                        copied = mv::framegen_counts().eyeCopies == c0.eyeCopies + 1;
                        mv::FramegenView e;
                        if (!copied || !mv::framegen_entry_for_tests(1, e) || !e.depth) return;
                        UINT w = 0, h = 0;
                        const std::vector<uint8_t> v =
                            read_sub0(r, e.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, bpp, w, h);
                        wrong = 0;
                        for (UINT i = 0; i < w * h; ++i) {
                            if (bpp == 4) {
                                float x;
                                std::memcpy(&x, &v[size_t(i) * 4], 4);
                                wrong += x == 0.25f ? 0 : 1;
                            } else {
                                uint16_t x;
                                std::memcpy(&x, &v[size_t(i) * 2], 2);
                                wrong += std::abs(int(x) - 16384) <= 1 ? 0 : 1;
                            }
                        }
                        // (mot is left in COPY_SOURCE by armOn: the next case moves it from there)
                    };
                    int wrong32 = 0, wrong16 = 0, err32 = 0, err16 = 0;
                    bool copied32 = false, copied16 = false;
                    // (mot rests in COPY_SOURCE after the first case)
                    stagedCase(DXGI_FORMAT_D32_FLOAT, 4, wrong32, copied32, err32);
                    stagedCase(DXGI_FORMAT_D16_UNORM, 2, wrong16, copied16, err16);
                    const bool stagedOk =
                        copied32 && wrong32 == 0 && err32 == 0 && copied16 && wrong16 == 0 && err16 == 0;
                    std::printf(
                        "ace gate p1-eye-staged: D32 copied=%d wrong=%d errors=%d; D16 copied=%d wrong=%d "
                        "errors=%d -> %s\n",
                        copied32 ? 1 : 0, wrong32, err32, copied16 ? 1 : 0, wrong16, err16,
                        stagedOk ? "PASS" : "CHECK (a depth-stencil depth not copied through the stage)");
                    check(stagedOk,
                          "framegen: depth-stencil depths (D32, D16) copied whole into the stage, the eye's "
                          "region from there, debug layer clean");
                    // A state the list's own barriers didn't set: refused (by state), nothing copied.
                    const mv::FramegenCounts n0 = mv::framegen_counts();
                    armOn(dep.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, true,
                          false, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    const int errN = errors("framegen not exact");
                    const mv::FramegenCounts n1 = mv::framegen_counts();
                    const bool refusedOk =
                        n1.refusedState == n0.refusedState + 1 && n1.eyeCopies == n0.eyeCopies && errN == 0;
                    std::printf("ace gate p1-eye-not-exact: refused by state +%llu, copies +%llu, errors=%d -> %s\n",
                                static_cast<unsigned long long>(n1.refusedState - n0.refusedState),
                                static_cast<unsigned long long>(n1.eyeCopies - n0.eyeCopies), errN,
                                refusedOk ? "FAIL as it must (no exact state: no copy)"
                                          : "CHECK (copied from a state "
                                            "not set by the list)");
                    check(refusedOk, "framegen: an input whose state the list didn't set is refused, nothing copied");
                    // (mot and dep rest in COPY_SOURCE here: the first case's barriers after its arm)
                    // 2d: the game's own FSR trigger (SQVFR_FOCUS_AA_GAME_FSR, its told vector scale): eye 1's vectors
                    // made render px by the scale pass on the game's list (RG16F), its frame delta kept (2-100 ms);
                    // with no flag (the DLSS arm) the same input is the plain copy, byte for byte. The list's heaps
                    // set before (as FSR's dispatch leaves them): put back after. With none set: refused.
                    ComPtr<ID3D12DescriptorHeap> fsrHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC fhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                                         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
                    r.device->CreateDescriptorHeap(&fhd, IID_PPV_ARGS(&fsrHeap));
                    // The game's compute state as FSR's dispatch leaves it (a root signature: b0 one constant, u0 a
                    // table; a pipeline writing that constant into u0): the scale pass puts it back after itself.
                    ComPtr<ID3D12RootSignature> gameRoot;
                    ComPtr<ID3D12PipelineState> gamePso;
                    {
                        D3D12_DESCRIPTOR_RANGE fgRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
                        D3D12_ROOT_PARAMETER fgRp[2] = {};
                        fgRp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                        fgRp[0].Constants = {0, 0, 1};
                        fgRp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                        fgRp[1].DescriptorTable = {1, &fgRange};
                        const D3D12_ROOT_SIGNATURE_DESC fgRd{2, fgRp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
                        ComPtr<ID3DBlob> fgBlob, fgErr, fgCode;
                        D3D12SerializeRootSignature(&fgRd, D3D_ROOT_SIGNATURE_VERSION_1, &fgBlob, &fgErr);
                        r.device->CreateRootSignature(0, fgBlob->GetBufferPointer(), fgBlob->GetBufferSize(),
                                                      IID_PPV_ARGS(&gameRoot));
                        static const char kGameCs[] =
                            "cbuffer c : register(b0) { uint v; }; RWBuffer<uint> u : register(u0);\n"
                            "[numthreads(1, 1, 1)] void main() { u[0] = v; }\n";
                        D3DCompile(kGameCs, sizeof(kGameCs) - 1, "game_cs", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                                   &fgCode, &fgErr);
                        D3D12_COMPUTE_PIPELINE_STATE_DESC fgPd{};
                        fgPd.pRootSignature = gameRoot.Get();
                        if (fgCode) fgPd.CS = {fgCode->GetBufferPointer(), fgCode->GetBufferSize()};
                        if (fgCode) r.device->CreateComputePipelineState(&fgPd, IID_PPV_ARGS(&gamePso));
                    }
                    mv::framegen_session_for_tests(r.device.Get());  // (the scale pass made at the session)
                    const auto armFsr = [&](bool flag, bool heaps, float frameMs) {
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        if (heaps) {
                            ID3D12DescriptorHeap* h[] = {fsrHeap.Get()};
                            r.list->SetDescriptorHeaps(1, h);
                        }
                        r.list->SetComputeRootSignature(gameRoot.Get());
                        r.list->SetPipelineState(gamePso.Get());
                        D3D12_RESOURCE_BARRIER fsB[2] = {};
                        fsB[0].Transition = {mot.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        fsB[1].Transition = {dep.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(2, fsB);
                        mv::FocusAaInputs in;
                        in.list = r.list.Get();
                        in.eye = 1;
                        in.colour = in.motion = mot.Get();
                        in.depth = dep.Get();
                        in.gameOutput = mot.Get();
                        for (auto& base : in.inputBase) base[0] = kEye, base[1] = 0;
                        in.basesGiven = true;
                        in.inputSize[0] = 48, in.inputSize[1] = 40;
                        in.sizeGiven = true;
                        in.motionScale[0] = 0.5f, in.motionScale[1] = 0.25f;
                        in.frameMs = frameMs;
                        in.flags = flag ? mv::kFocusAaGameFsr : 0;
                        mv::focus_aa_arm(in);
                        for (D3D12_RESOURCE_BARRIER& fsX : fsB)
                            fsX.Transition = {fsX.Transition.pResource, 0, fsX.Transition.StateAfter,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE};
                        r.list->ResourceBarrier(2, fsB);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    };
                    (void)errors("framegen game fsr before");
                    const mv::FramegenCounts s0 = mv::framegen_counts();
                    armFsr(true, true, 11.1f);
                    const int errS = errors("framegen game fsr scaled");
                    const mv::FramegenCounts s1 = mv::framegen_counts();
                    mv::FramegenView es;
                    const bool gotS = mv::framegen_entry_for_tests(1, es);
                    const DXGI_FORMAT sf = gotS && es.motion ? es.motion->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
                    int wrongS = -1;
                    UINT fsW = 0, fsH = 0;
                    if (gotS && sf == DXGI_FORMAT_R16G16_FLOAT) {
                        const std::vector<uint8_t> fsM =
                            read_sub0(r, es.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 4, fsW, fsH);
                        wrongS = 0;
                        for (UINT y = 0; y < fsH; ++y)
                            for (UINT x = 0; x < fsW; ++x) {
                                uint16_t fsHv[2];
                                std::memcpy(fsHv, &fsM[(size_t(y) * fsW + x) * 4], 4);
                                const float fsWant[2] = {float(x + kEye) * 0.5f, float(y + 1000) * 0.25f};
                                wrongS += mv::fg_half(fsHv[0]) == fsWant[0] && mv::fg_half(fsHv[1]) == fsWant[1] ? 0 : 1;
                            }
                    }
                    const bool msOk = gotS && es.frameTimeMs == 11.1f;
                    // The DLSS arm (no flag), the same input: the plain copy, the source's format, byte for byte.
                    armFsr(false, true, 11.1f);
                    const int errP = errors("framegen plain arm");
                    mv::FramegenView ep;
                    const bool gotP = mv::framegen_entry_for_tests(1, ep);
                    const DXGI_FORMAT pf = gotP && ep.motion ? ep.motion->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
                    int wrongP = -1;
                    if (gotP && pf == DXGI_FORMAT_R32G32_FLOAT) {
                        UINT fsPw = 0, fsPh = 0;
                        const std::vector<uint8_t> fsM =
                            read_sub0(r, ep.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 8, fsPw, fsPh);
                        wrongP = 0;
                        for (UINT y = 0; y < fsPh; ++y)
                            for (UINT x = 0; x < fsPw; ++x) {
                                float fsV2[2];
                                std::memcpy(fsV2, &fsM[(size_t(y) * fsPw + x) * 8], 8);
                                wrongP += fsV2[0] == float(x + kEye) && fsV2[1] == float(y + 1000) ? 0 : 1;
                            }
                    }
                    const bool fsPlainOk = gotP && wrongP == 0 && ep.frameTimeMs == 0 && errP == 0;
                    // No heaps set on the list: the scale pass couldn't put them back: refused, nothing copied.
                    const mv::FramegenCounts nh0 = mv::framegen_counts();
                    armFsr(true, false, 11.1f);
                    const int errH = errors("framegen game fsr no heaps");
                    const mv::FramegenCounts nh1 = mv::framegen_counts();
                    const bool noHeapsOk =
                        nh1.refusedOther == nh0.refusedOther + 1 && nh1.eyeCopies == nh0.eyeCopies && errH == 0;
                    const bool scaledOk = gotS && s1.eyeCopies == s0.eyeCopies + 1 && fsW == 48 && fsH == 40 &&
                                          wrongS == 0 && msOk && errS == 0;
                    std::printf(
                        "ace gate p1-eye-game-fsr: eye 1 told x 0.5,0.25: ours fmt %d %ux%u wrong=%d, frame ms %g; "
                        "the DLSS arm fmt %d wrong=%d frame ms %g (plain, byte for byte); no heaps refused=%d; "
                        "debug errors %d/%d/%d -> %s\n",
                        static_cast<int>(sf), fsW, fsH, wrongS, gotS ? es.frameTimeMs : -1.0f, static_cast<int>(pf),
                        wrongP, gotP ? ep.frameTimeMs : -1.0f, noHeapsOk ? 1 : 0, errS, errP, errH,
                        scaledOk && fsPlainOk && noHeapsOk ? "PASS" : "CHECK (see the framegen lines in the log)");
                    check(scaledOk, "framegen: the game's FSR arm's vectors made render px by its told scale (RG16F)");
                    check(fsPlainOk, "framegen: the DLSS arm (no flag) stays the plain copy, byte for byte");
                    check(noHeapsOk, "framegen: no heaps known on the list: the scale pass refuses, nothing copied");
                    // Control: today's copy for every arm (what the DLSS arm still does) hands the game's FSR vectors
                    // as they are: x not x 0.5, so frame generation would push by the wrong amount.
                    const bool controlScaled = wrongP == 0 && pf != DXGI_FORMAT_R16G16_FLOAT;
                    std::printf(
                        "ace gate p1-eye-game-fsr control: the plain copy of the game's FSR input (today's rule): "
                        "fmt %d, vectors as the game gives them (x %g where render px is %g) -> %s\n",
                        static_cast<int>(pf), float(kEye), float(kEye) * 0.5f,
                        controlScaled ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
                    check(controlScaled, "framegen control: the plain copy isn't render px for a told scale");
                    // 2e: the game's state is back after the scale pass: heaps A with a graphics table (the game's),
                    // then heaps B with the compute state (as FSR's dispatch leaves it: its own heap); our pass; then a
                    // game dispatch recorded with nothing set again writes its constant through its table (its
                    // pipeline, root signature, constant and table put back), and the graphics table of heap A isn't
                    // put back while B is bound (stale). Control: every record put back, as before.
                    ComPtr<ID3D12DescriptorHeap> heapA;
                    r.device->CreateDescriptorHeap(&fhd, IID_PPV_ARGS(&heapA));
                    ComPtr<ID3D12RootSignature> gfxRoot;
                    {
                        D3D12_DESCRIPTOR_RANGE fgRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
                        D3D12_ROOT_PARAMETER fgRp{};
                        fgRp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                        fgRp.DescriptorTable = {1, &fgRange};
                        const D3D12_ROOT_SIGNATURE_DESC fgRd{1, &fgRp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
                        ComPtr<ID3DBlob> fgBlob, fgErr;
                        D3D12SerializeRootSignature(&fgRd, D3D_ROOT_SIGNATURE_VERSION_1, &fgBlob, &fgErr);
                        r.device->CreateRootSignature(0, fgBlob->GetBufferPointer(), fgBlob->GetBufferSize(),
                                                      IID_PPV_ARGS(&gfxRoot));
                    }
                    ComPtr<ID3D12Resource> outBuf, outRead;
                    {
                        const D3D12_HEAP_PROPERTIES fgHp{D3D12_HEAP_TYPE_DEFAULT}, fgHr{D3D12_HEAP_TYPE_READBACK};
                        D3D12_RESOURCE_DESC fgBd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                               {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                        r.device->CreateCommittedResource(&fgHp, D3D12_HEAP_FLAG_NONE, &fgBd,
                                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(&outBuf));
                        fgBd.Flags = D3D12_RESOURCE_FLAG_NONE;
                        r.device->CreateCommittedResource(&fgHr, D3D12_HEAP_FLAG_NONE, &fgBd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                          nullptr, IID_PPV_ARGS(&outRead));
                        D3D12_UNORDERED_ACCESS_VIEW_DESC fgUd{};
                        fgUd.Format = DXGI_FORMAT_R32_UINT;
                        fgUd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                        fgUd.Buffer.NumElements = 64;
                        r.device->CreateUnorderedAccessView(outBuf.Get(), nullptr, &fgUd,
                                                            fsrHeap->GetCPUDescriptorHandleForHeapStart());
                    }
                    const auto backCase = [&](uint32_t& written, uint64_t& skipped, int& errs, bool& copied) {
                        const uint64_t skipped0 = mv::stale_tables_skipped_for_tests();
                        const mv::FramegenCounts b0 = mv::framegen_counts();
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        ID3D12DescriptorHeap* fgHa[] = {heapA.Get()};
                        r.list->SetDescriptorHeaps(1, fgHa);
                        r.list->SetGraphicsRootSignature(gfxRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, heapA->GetGPUDescriptorHandleForHeapStart());
                        ID3D12DescriptorHeap* fgHb[] = {fsrHeap.Get()};  // (FSR's own heap)
                        r.list->SetDescriptorHeaps(1, fgHb);
                        r.list->SetComputeRootSignature(gameRoot.Get());
                        r.list->SetPipelineState(gamePso.Get());
                        r.list->SetComputeRoot32BitConstant(0, 0xC0FFEEu, 0);
                        r.list->SetComputeRootDescriptorTable(1, fsrHeap->GetGPUDescriptorHandleForHeapStart());
                        D3D12_RESOURCE_BARRIER fb[2] = {};
                        fb[0].Transition = {mot.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        fb[1].Transition = {dep.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(2, fb);
                        mv::FocusAaInputs in;
                        in.list = r.list.Get();
                        in.eye = 1;
                        in.colour = in.motion = mot.Get();
                        in.depth = dep.Get();
                        in.gameOutput = mot.Get();
                        for (auto& base : in.inputBase) base[0] = kEye, base[1] = 0;
                        in.basesGiven = true;
                        in.inputSize[0] = 48, in.inputSize[1] = 40;
                        in.sizeGiven = true;
                        in.motionScale[0] = 0.5f, in.motionScale[1] = 0.25f;
                        in.flags = mv::kFocusAaGameFsr;
                        mv::focus_aa_arm(in);
                        r.list->Dispatch(1, 1, 1);  // (the game's next work: nothing of its state set again)
                        for (D3D12_RESOURCE_BARRIER& fx : fb)
                            fx.Transition = {fx.Transition.pResource, 0, fx.Transition.StateAfter,
                                             D3D12_RESOURCE_STATE_COPY_SOURCE};
                        r.list->ResourceBarrier(2, fb);
                        D3D12_RESOURCE_BARRIER ob{};
                        ob.Transition = {outBuf.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE};
                        r.list->ResourceBarrier(1, &ob);
                        r.list->CopyBufferRegion(outRead.Get(), 0, outBuf.Get(), 0, 4);
                        std::swap(ob.Transition.StateBefore, ob.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &ob);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                        errs = errors("framegen scale pass: the game's state back");
                        copied = mv::framegen_counts().eyeCopies == b0.eyeCopies + 1;
                        void* p = nullptr;
                        written = 0;
                        if (SUCCEEDED(outRead->Map(0, nullptr, &p))) {
                            std::memcpy(&written, p, 4);
                            const D3D12_RANGE none{0, 0};
                            outRead->Unmap(0, &none);
                        }
                        skipped = mv::stale_tables_skipped_for_tests() - skipped0;
                    };
                    uint32_t wroteNew = 0, wroteOld = 0;
                    uint64_t skippedNew = 0, skippedOld = 0;
                    int errNew = -1, errOld = -1;
                    bool copiedNew = false, copiedOld = false;
                    backCase(wroteNew, skippedNew, errNew, copiedNew);
                    const bool backOk = copiedNew && wroteNew == 0xC0FFEEu && skippedNew >= 1 && errNew == 0;
                    std::printf(
                        "ace gate p1-scale-pass-state: after our pass a game dispatch with nothing set again wrote "
                        "0x%x (want 0xc0ffee: its pipeline, root signature, constant and table back); stale tables "
                        "not put back %llu (heap A's graphics table while B is bound); copied=%d; debug errors %d -> "
                        "%s\n",
                        wroteNew, static_cast<unsigned long long>(skippedNew), copiedNew ? 1 : 0, errNew,
                        backOk ? "PASS" : "CHECK (the game's state not back, or a stale table put back)");
                    check(backOk, "framegen: the game's compute state back after the scale pass, stale tables not");
                    mv::set_stale_tables_for_tests(true);
                    backCase(wroteOld, skippedOld, errOld, copiedOld);
                    mv::set_stale_tables_for_tests(false);
                    const bool oldStale = skippedOld == 0;  // (heap A's table put back under heap B)
                    std::printf(
                        "ace gate p1-scale-pass-state control: every record put back (before the heap generations): "
                        "stale tables not put back %llu, debug errors %d -> %s\n",
                        static_cast<unsigned long long>(skippedOld), errOld,
                        oldStale ? "FAIL as it must (heap A's graphics table set while heap B is bound)"
                                 : "PASS (CHECK: the control should fail)");
                    check(oldStale, "framegen control: the old restore puts heap A's table back under heap B");
                    // No pipeline or compute root signature known on the list (heaps set): the scale pass couldn't put
                    // them back: refused, nothing copied.
                    {
                        const mv::FramegenCounts q0 = mv::framegen_counts();
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        ID3D12DescriptorHeap* fgHb[] = {fsrHeap.Get()};
                        r.list->SetDescriptorHeaps(1, fgHb);
                        D3D12_RESOURCE_BARRIER fb[2] = {};
                        fb[0].Transition = {mot.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        fb[1].Transition = {dep.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(2, fb);
                        mv::FocusAaInputs in;
                        in.list = r.list.Get();
                        in.eye = 1;
                        in.colour = in.motion = mot.Get();
                        in.depth = dep.Get();
                        in.gameOutput = mot.Get();
                        for (auto& base : in.inputBase) base[0] = kEye, base[1] = 0;
                        in.basesGiven = true;
                        in.inputSize[0] = 48, in.inputSize[1] = 40;
                        in.sizeGiven = true;
                        in.motionScale[0] = 0.5f, in.motionScale[1] = 0.25f;
                        in.flags = mv::kFocusAaGameFsr;
                        mv::focus_aa_arm(in);
                        for (D3D12_RESOURCE_BARRIER& fx : fb)
                            fx.Transition = {fx.Transition.pResource, 0, fx.Transition.StateAfter,
                                             D3D12_RESOURCE_STATE_COPY_SOURCE};
                        r.list->ResourceBarrier(2, fb);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                        const int errQ = errors("framegen scale pass: no pipeline known");
                        const mv::FramegenCounts q1 = mv::framegen_counts();
                        const bool noPsoOk =
                            q1.refusedOther == q0.refusedOther + 1 && q1.eyeCopies == q0.eyeCopies && errQ == 0;
                        std::printf(
                            "ace gate p1-scale-pass-no-pipeline: heaps known, no pipeline or compute root signature: "
                            "refused=%d, copies +%llu, debug errors %d -> %s\n",
                            noPsoOk ? 1 : 0, static_cast<unsigned long long>(q1.eyeCopies - q0.eyeCopies), errQ,
                            noPsoOk ? "PASS" : "CHECK (recorded with nothing to put back)");
                        check(noPsoOk, "framegen: no pipeline or root signature known: the scale pass refuses");
                    }
                    // A session on another device: the scale pass's objects made again for that device, never the
                    // old one's. (D3D12 gives one device per adapter, so a second WARP device is this one: the other
                    // session here is one with no device, after which nothing is made; then back on this one, made
                    // again.) Control: the latch before (made once, never again) would still answer this device's
                    // objects for the other session.
                    {
                        const void* first = mv::framegen_scale_device_for_tests();
                        mv::framegen_session_for_tests(nullptr);
                        const void* other = mv::framegen_scale_device_for_tests();
                        mv::framegen_session_for_tests(r.device.Get());
                        const void* back = mv::framegen_scale_device_for_tests();
                        const bool devOk = first == r.device.Get() && other == nullptr && back == r.device.Get();
                        std::printf(
                            "ace gate p1-scale-pass-device: made for this device=%d, none kept for another session's "
                            "(no device)=%d, made again back on this one=%d -> %s\n",
                            first == r.device.Get() ? 1 : 0, other == nullptr ? 1 : 0, back == r.device.Get() ? 1 : 0,
                            devOk ? "PASS" : "CHECK");
                        check(devOk, "framegen: the scale pass's objects belong to the session's device");
                        const bool latchStale = other != first;  // (the latch before would answer `first`)
                        std::printf(
                            "ace gate p1-scale-pass-device control: the latch before (made once) answers the first "
                            "device's objects for the other session, which differs from what it gets now=%d -> %s\n",
                            latchStale ? 1 : 0, latchStale ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
                        check(latchStale, "framegen control: a made-once latch keeps the first device's objects");
                    }
                    {  // Live eyes taken (the paced D3D12 engine, framegen_live.h): the first copy at a ring size not
                        // made yet is refused while it is made on a thread of its own (its frame shown twice), a later
                        // one copied into it. Control: the old path (not taken) copies at once, making it inline.
                        // (the inputs rest in COPY_SOURCE here, where the gates above leave them and armOn puts them)
                        const D3D12_RESOURCE_STATES cd = D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                    nr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        mv::set_framegen_takes_live_eyes(true);
                        const uint64_t l0 = mv::framegen_counts().eyeCopies;
                        armOn(dep.Get(), cd, nr, nullptr, true, true, cd);
                        const bool waited = mv::framegen_counts().eyeCopies == l0;
                        bool copied = false;
                        for (int i = 0; i < 200 && !copied; ++i) {
                            Sleep(5);
                            armOn(dep.Get(), cd, nr, nullptr, true, true, cd);
                            copied = mv::framegen_counts().eyeCopies > l0;
                        }
                        mv::FramegenView lv;
                        const bool got = mv::framegen_entry_for_tests(1, lv) && lv.width == 48 && lv.height == 40;
                        const int errL = errors("framegen live rings");
                        const bool liveOk = waited && copied && got && errL == 0;
                        std::printf(
                            "ace gate p1-framegen-live-rings: the first copy waited for its ring=%d, copied once it "
                            "was there=%d, entry %ux%u, debug errors %d -> %s\n",
                            waited ? 1 : 0, copied ? 1 : 0, lv.width, lv.height, errL, liveOk ? "PASS" : "CHECK");
                        check(liveOk, "framegen: live rings made on a thread of their own, the copy into them after");
                        mv::set_framegen_takes_live_eyes(false);
                        const uint64_t c0 = mv::framegen_counts().eyeCopies;
                        armOn(dep.Get(), cd, nr, nullptr, true, true, cd);
                        const bool atOnce = mv::framegen_counts().eyeCopies > c0;
                        std::printf(
                            "ace gate p1-framegen-live-rings control: not taken, copied at once (no wait)=%d -> %s\n",
                            atOnce ? 1 : 0, atOnce ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
                        check(atOnce, "framegen control: the old path copies at once");
                        framegen_maker_checks();  // (the real makers, this session's device)
                    }
                    mv::set_framegen_for_tests(false);
                }
                // 3: the work queued in A, submitted in an earlier call than B's final pass
                fake.pattern = pat[0].Get();
                mv::deferred_views(v0, d0);
                recordA(true);
                {
                    ID3D12CommandList* lists[] = {aList.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                }
                recordB(false);
                {
                    ID3D12CommandList* lists[] = {bList.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                mv::deferred_views(v1, d1);
                const int earlierVs1 = differ(focusImage(), img1);
                const bool earlierOk = v1 == v0 + 2 && earlierVs1 == 0;
                // 4: B reset after its capture and closed empty before it was submitted: no deferred list
                mv::deferred_counts(l0, fin0, x0);
                recordB(false);
                bAlloc->Reset();
                bList->Reset(bAlloc.Get(), nullptr);
                bList->Close();
                {
                    ID3D12CommandList* lists[] = {bList.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                mv::deferred_counts(l1, fin1, x1);
                const bool resetOk = l1 == l0 && fin1 == fin0;
                // 5: two threads submitting on the one queue at once, four rounds
                mv::deferred_counts(l0, fin0, x0);
                for (int round = 0; round < 4; ++round) {
                    recordA(false);
                    recordB(false);
                    std::thread sa([&] {
                        ID3D12CommandList* lists[] = {aList.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                    });
                    std::thread sb([&] {
                        ID3D12CommandList* lists[] = {bList.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                    });
                    sa.join();
                    sb.join();
                    r.wait();
                }
                mv::deferred_counts(l1, fin1, x1);
                const bool threadsOk = fin1 == fin0 + 4 && x1 == x0;
                const bool deferredOk =
                    plainOk && aaOk && earlierOk && resetOk && threadsOk && errors("deferred redraw") == 0;
                std::printf(
                    "d3d12 multiview gate focus aa deferred: plain_wrong=%d aa_vs_plain=%d of %d pattern_1_vs_2=%d "
                    "earlier_call=%d reset=%d two_threads=%d -> %s\n",
                    plainWrong, aa1, total, aa12, earlierOk ? 1 : 0, resetOk ? 1 : 0, threadsOk ? 1 : 0,
                    deferredOk ? "PASS" : "CHECK (see the FAIL lines)");
                fake.pattern = nullptr;
                // Slot 102 a texture made in PIXEL_SHADER_RESOURCE that no barrier ever moved: its initial state is
                // its state (it can't be promoted out of it or decay): drawn again. Control 1: a writable one made in COMMON.
                D3D12_RESOURCE_DESC fd = expo->GetDesc();
                ComPtr<ID3D12Resource> fresh, freshCommon;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &fd,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&fresh));
                fd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;  // (writable: no read as it is)
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &fd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&freshCommon));
                r.device->CreateShaderResourceView(fresh.Get(), &sv2, cpuAt(big.Get(), 102));
                mv::deferred_counts(l0, fin0, x0);
                both(false);
                mv::deferred_counts(l1, fin1, x1);
                const bool initialTaken = x1 == x0 && fin1 == fin0 + 1;
                std::printf(
                    "d3d12 multiview gate focus aa deferred initial state: a texture made in "
                    "PIXEL_SHADER_RESOURCE, never moved, drawn again=%d -> %s\n",
                    initialTaken ? 1 : 0, initialTaken ? "PASS" : "CHECK");
                r.device->CreateShaderResourceView(freshCommon.Get(), &sv2, cpuAt(big.Get(), 102));
                mv::deferred_counts(l0, fin0, x0);
                both(false);
                mv::deferred_counts(l1, fin1, x1);
                const bool unknownRefused = x1 == x0 + 1 && fin1 == fin0 && initialTaken;
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a writable texture made in COMMON, never moved, "
                    "redrawn=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(fin1 - fin0),
                    unknownRefused ? "FAIL as it must" : "CHECK (drawn again from a guessed state)");
                // Control 3: slot 102 rewritten after B was recorded, before its submission (legal for a volatile
                // range: the GPU reads it at execution): the capture's reads are stale.
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (the exposure: known)
                mv::deferred_counts(l0, fin0, x0);
                recordA(false);
                recordB(false);
                r.device->CreateShaderResourceView(fresh.Get(), &sv2, cpuAt(big.Get(), 102));
                {
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get()};
                    r.queue->ExecuteCommandLists(2, lists);
                    r.wait();
                }
                mv::deferred_counts(l1, fin1, x1);
                const bool rewriteRefused = x1 == x0 + 1 && fin1 == fin0;
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a read descriptor rewritten after "
                    "recording, redrawn=%llu -> %s\n",
                    static_cast<unsigned long long>(fin1 - fin0),
                    rewriteRefused ? "FAIL as it must" : "CHECK (drawn again with stale barriers)");
                // Control 2: slot 102 a simultaneous-access room texture (B moves it; its state still decays).
                D3D12_RESOURCE_DESC simd = colour->GetDesc();
                simd.DepthOrArraySize = 1;
                simd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
                ComPtr<ID3D12Resource> sim;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &simd, D3D12_RESOURCE_STATE_COMMON,
                                                  nullptr, IID_PPV_ARGS(&sim));
                bool simRefused = false;
                if (sim) {
                    r.device->CreateShaderResourceView(sim.Get(), &sv2, cpuAt(big.Get(), 102));
                    extra = sim.Get();
                    extraMove = true;
                    mv::deferred_counts(l0, fin0, x0);
                    both(false);
                    mv::deferred_counts(l1, fin1, x1);
                    simRefused = x1 == x0 + 1 && fin1 == fin0;
                    extra = nullptr;
                    extraMove = false;
                }
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a simultaneous-access room, redrawn=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(fin1 - fin0),
                    simRefused ? "FAIL as it must" : "CHECK (drawn again from a decaying state)");
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (the exposure back)
                // ---- the second review's checks (each: its counts before and after one frame) ----
                uint64_t v0b = 0, d0b = 0, v1b = 0, d1b = 0;
                const auto frameCounts = [&](auto&& run) {
                    mv::deferred_counts(l0, fin0, x0);
                    mv::deferred_views(v0b, d0b);
                    run();
                    mv::deferred_counts(l1, fin1, x1);
                    mv::deferred_views(v1b, d1b);
                };
                fake.pattern = pat[0].Get();
                // (a) the image found in the layer's order: frame() at xrEndFrame, then debug_image.
                uint64_t m0 = 0, w0 = 0, m1 = 0, w1 = 0;
                both(false);  // (a whole frame first: the controls above submitted frames without ending them)
                (void)focusImage();
                mv::deferred_image_counts(m0, w0);
                both(false);
                (void)focusImage();
                mv::deferred_image_counts(m1, w1);
                const bool matched = m1 == m0 + 1;
                std::printf(
                    "d3d12 multiview gate focus aa deferred image: this frame's list found=%llu (waited on "
                    "another queue %llu) -> %s\n",
                    static_cast<unsigned long long>(m1 - m0), static_cast<unsigned long long>(w1 - w0),
                    matched ? "PASS" : "CHECK");
                // (b) a room heldByCapture only by a capture that is dropped (its list reset unsubmitted), a job using that
                // room queued on another list: the release drops the job under the jobs' lock (no self-deadlock).
                bool released = false;
                {
                    D3D12_RESOURCE_DESC roomDesc2 = colour->GetDesc();
                    ComPtr<ID3D12Resource> room2;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &roomDesc2,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&room2));
                    aAlloc->Reset();
                    aList->Reset(aAlloc.Get(), nullptr);
                    mv::queue_focus_job_for_tests(aList.Get(), 0, colour.Get(), colour.Get(), colour.Get(),
                                                  room2.Get());
                    aList->Close();
                    recordB(false);
                    const bool heldByCapture = mv::hold_in_capture_for_tests(bList.Get(), room2.Get());
                    room2.Reset();
                    mv::deferred_views(v0b, d0b);
                    bAlloc->Reset();
                    bList->Reset(bAlloc.Get(), nullptr);  // (the capture dropped: room2's last reference)
                    bList->Close();
                    mv::deferred_views(v1b, d1b);
                    released = heldByCapture && d1b == d0b + 1;
                }
                std::printf(
                    "d3d12 multiview gate focus aa deferred release: a room freed by a dropped capture, its "
                    "queued job dropped=%d -> %s\n",
                    released ? 1 : 0, released ? "PASS" : "CHECK");
                // (c) one eye's hand-back target a room the final pass doesn't read: that eye dropped, the other done.
                D3D12_RESOURCE_DESC rd4 = colour->GetDesc();
                ComPtr<ID3D12Resource> otherRoom;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd4, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&otherRoom));
                jobTarget[0] = otherRoom.Get();
                frameCounts([&] {
                    recordA(true);
                    recordB(false);
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get()};
                    r.queue->ExecuteCommandLists(2, lists);
                    r.wait();
                });
                jobTarget[0] = colour.Get();
                const bool notRead = v1b == v0b + 1 && d1b == d0b + 1 && fin1 == fin0 + 1;
                const uint64_t notReadDone = v1b - v0b, notReadDropped = d1b - d0b;
                // (c2) an input room written after the trigger (slice 0, as ACE's composite of its upscaled output
                // into the scene colour; here a room the final pass doesn't read, so later checks keep their image):
                // the focus AA runs on the end-of-submission contents, both eyes done.
                writeAfter = pat[1].Get();
                writeInto = otherRoom.Get();
                jobDepth = otherRoom.Get();
                frameCounts([&] {
                    recordA(true);
                    recordB(false);
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get()};
                    r.queue->ExecuteCommandLists(2, lists);
                    r.wait();
                });
                writeAfter = nullptr;
                writeInto = nullptr;
                jobDepth = colour.Get();
                const bool afterRuns = v1b == v0b + 2 && d1b == d0b && fin1 == fin0 + 1;
                std::printf(
                    "d3d12 multiview gate focus aa deferred written after: an input room written after the "
                    "trigger, done=%llu dropped=%llu -> %s\n",  // (its line in the log names the copy)
                    static_cast<unsigned long long>(v1b - v0b), static_cast<unsigned long long>(d1b - d0b),
                    afterRuns ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a hand-back target the final pass doesn't "
                    "read, done=%llu dropped=%llu -> %s\n",
                    static_cast<unsigned long long>(notReadDone), static_cast<unsigned long long>(notReadDropped),
                    notRead ? "FAIL as it must" : "CHECK (AA run where it's never seen)");
                // A refused frame: no deferred redraw, its armed AA dropped (the fake upscaler would write pattern 2
                // over pattern 1 in slice 1), the image the game list's redraw made (as the frame before it).
                // (`inList` false: the core's own redraw in the game's list refuses that pass too, so no image is
                // made and only "no deferred redraw, no AA" is checked)
                const auto refusedPlain = [&](const char* what, bool inList = true) {
                    const auto saveC = recordC;
                    recordC = nullptr;
                    both(false);
                    const std::vector<uint8_t> before = focusImage();
                    recordC = saveC;
                    fake.pattern = pat[1].Get();
                    frameCounts([&] { both(true); });
                    fake.pattern = pat[0].Get();
                    const int wrong = differ(before, focusImage());
                    const bool ok = inList ? x1 == x0 + 1 && fin1 == fin0 && v1b == v0b && d1b >= d0b + 2 && wrong == 0
                                           : fin1 == fin0 && v1b == v0b;
                    std::printf(
                        "d3d12 multiview gate focus aa deferred control: %s, redrawn=%llu aa_done=%llu "
                        "image_wrong=%d -> %s\n",
                        what, static_cast<unsigned long long>(fin1 - fin0), static_cast<unsigned long long>(v1b - v0b),
                        wrong, ok ? "FAIL as it must" : "CHECK (drawn again, or the image isn't the plain one)");
                    return ok;
                };
                // (d) written later in the same call: C copies the exposure's own value into it after B.
                ComPtr<ID3D12Resource> expo2;
                D3D12_RESOURCE_DESC ed = expo->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ed, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&expo2));
                {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    D3D12_RESOURCE_BARRIER b2[2] = {};
                    b2[0].Transition = {expo.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(1, b2);
                    r.list->CopyResource(expo2.Get(), expo.Get());
                    std::swap(b2[0].Transition.StateBefore, b2[0].Transition.StateAfter);
                    b2[1].Transition = {expo2.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(2, b2);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                recordC = [&](ID3D12GraphicsCommandList* c) { c->CopyResource(expo.Get(), expo2.Get()); };
                const bool laterCopy = refusedPlain("a texture it reads copied into later in the call");
                // (e) a root UAV in the final pass's root signature.
                recordC = nullptr;
                D3D12_ROOT_PARAMETER up2p[2] = {gp, {}};
                up2p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                up2p[1].Descriptor = {0, 9};
                up2p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                const auto uBlob = serialize({2, up2p, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                ComPtr<ID3D12RootSignature> uRoot;
                r.device->CreateRootSignature(0, uBlob.data(), uBlob.size(), IID_PPV_ARGS(&uRoot));
                D3D12_GRAPHICS_PIPELINE_STATE_DESC uPsoDesc = tp;
                uPsoDesc.pRootSignature = uRoot.Get();
                ComPtr<ID3D12PipelineState> uPso;
                r.device->CreateGraphicsPipelineState(&uPsoDesc, IID_PPV_ARGS(&uPso));
                bool rootUav = false;
                if (uRoot && uPso) {
                    bRoot = uRoot.Get();
                    bPso = uPso.Get();
                    bRootUav = hist->GetGPUVirtualAddress();
                    rootUav =
                        refusedPlain("a root UAV (its writes unknown: not redrawn in the game's list either)", false);
                    bRoot = gRoot.Get();
                    bPso = tonemapPso.Get();
                    bRootUav = 0;
                }
                // (f) a predicated final pass (the predicate lets it draw).
                D3D12_RESOURCE_DESC pb = expo->GetDesc();
                pb = {D3D12_RESOURCE_DIMENSION_BUFFER,
                      0,
                      256,
                      1,
                      1,
                      1,
                      DXGI_FORMAT_UNKNOWN,
                      {1, 0},
                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                      D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> predBuf;  // (zeroed at creation: NOT_EQUAL_ZERO draws)
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pb, D3D12_RESOURCE_STATE_PREDICATION,
                                                  nullptr, IID_PPV_ARGS(&predBuf));
                bPredicate = predBuf.Get();
                const bool predicated = refusedPlain("a predicated final pass");
                bPredicate = nullptr;
                // (g) a clear and a draw into a texture the final pass reads, later in the call (slot 102 a render
                // target texture of the right size; its states set through the hooked queue first).
                D3D12_RESOURCE_DESC rtDesc = expo->GetDesc();
                rtDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
                rtDesc.Width = rtDesc.Height = 4;
                rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                ComPtr<ID3D12Resource> rtTex;
                ComPtr<ID3D12DescriptorHeap> rtHeap;
                // (made in the state it is read in: WARP's GPU-based validation can lose a new texture's barrier)
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rtDesc,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&rtTex));
                const D3D12_DESCRIPTOR_HEAP_DESC rth{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                r.device->CreateDescriptorHeap(&rth, IID_PPV_ARGS(&rtHeap));
                const D3D12_CPU_DESCRIPTOR_HANDLE rtTexRtv = rtHeap->GetCPUDescriptorHandleForHeapStart();
                D3D12_RENDER_TARGET_VIEW_DESC rtvd{};
                rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                r.device->CreateRenderTargetView(rtTex.Get(), &rtvd, rtTexRtv);
                D3D12_SHADER_RESOURCE_VIEW_DESC rsv = sv2;
                rsv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                r.device->CreateShaderResourceView(rtTex.Get(), &rsv, cpuAt(big.Get(), 102));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 110), cpuAt(stage.Get(), 0),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (C's draw reads 110-112)
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 111));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 112), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                {
                    ComPtr<ID3D12CommandAllocator> sa;
                    ComPtr<ID3D12GraphicsCommandList> sl;
                    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sa));
                    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sa.Get(), nullptr,
                                                IID_PPV_ARGS(&sl));
                    const float zero[4] = {};
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {rtTex.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET};
                    sl->ResourceBarrier(1, &b);
                    sl->ClearRenderTargetView(rtTexRtv, zero, 0, nullptr);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    sl->ResourceBarrier(1, &b);
                    sl->Close();
                    ID3D12CommandList* lists[] = {sl.Get()};
                    r.queue->ExecuteCommandLists(1, lists);  // (through the hook: the book has its state)
                    r.wait();
                }
                frameCounts([&] { both(false); });
                const bool rtKnown = fin1 == fin0 + 1 && x1 == x0;  // (without C: drawn again)
                const auto intoRt = [&](ID3D12GraphicsCommandList* c, bool draw) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {rtTex.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET};
                    c->ResourceBarrier(1, &b);
                    D3D12_RESOURCE_BARRIER reads[3] = {};  // (C's draw reads the scene colour, veil and exposure)
                    reads[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    reads[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    reads[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    if (draw) {
                        c->ResourceBarrier(3, reads);
                        ID3D12DescriptorHeap* hs[] = {big.Get()};
                        c->SetDescriptorHeaps(1, hs);
                        c->SetPipelineState(tonemapPso.Get());
                        c->OMSetRenderTargets(1, &rtTexRtv, FALSE, nullptr);
                        const D3D12_VIEWPORT vp{0, 0, 4, 4, 0, 1};
                        const D3D12_RECT sc4{0, 0, 4, 4};
                        c->RSSetViewports(1, &vp);
                        c->RSSetScissorRects(1, &sc4);
                        c->SetGraphicsRootSignature(gRoot.Get());
                        c->SetGraphicsRootDescriptorTable(0, gpuAt(110));
                        c->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        c->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : reads) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        c->ResourceBarrier(3, reads);
                    } else {
                        const float zero[4] = {};
                        c->ClearRenderTargetView(rtTexRtv, zero, 0, nullptr);
                    }
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    c->ResourceBarrier(1, &b);
                };
                recordC = [&](ID3D12GraphicsCommandList* c) { intoRt(c, false); };
                frameCounts([&] { both(false); });
                const bool laterClear = x1 == x0 + 1 && fin1 == fin0;
                recordC = [&](ID3D12GraphicsCommandList* c) { intoRt(c, true); };
                frameCounts([&] { both(false); });
                const bool laterDraw = x1 == x0 + 1 && fin1 == fin0;
                recordC = nullptr;
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: written later by a clear=%d, by a draw=%d "
                    "(without them drawn again=%d) -> %s\n",
                    laterClear ? 1 : 0, laterDraw ? 1 : 0, rtKnown ? 1 : 0,
                    laterClear && laterDraw && rtKnown ? "FAIL as it must" : "CHECK");
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (the exposure back)
                // (h) the blend factor replayed: the deferred image equals the game list's (focus_aa off) one.
                D3D12_GRAPHICS_PIPELINE_STATE_DESC bp = tp;
                D3D12_RENDER_TARGET_BLEND_DESC& rb0 = bp.BlendState.RenderTarget[0];
                rb0.BlendEnable = TRUE;
                rb0.SrcBlend = rb0.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
                rb0.DestBlend = rb0.DestBlendAlpha = D3D12_BLEND_ZERO;
                rb0.BlendOp = rb0.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                rb0.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                ComPtr<ID3D12PipelineState> blendPso;
                r.device->CreateGraphicsPipelineState(&bp, IID_PPV_ARGS(&blendPso));
                bool blendOk = false;
                int blendDiff = -1, blendVsPlain = -1;
                if (blendPso) {
                    bPso = blendPso.Get();
                    bBlendSet = true;
                    mv::set_focus_aa_for_tests(false, 0);
                    both(false);
                    const std::vector<uint8_t> inList = focusImage();
                    mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                    frameCounts([&] { both(false); });
                    const std::vector<uint8_t> deferredImg = focusImage();
                    blendDiff = differ(inList, deferredImg);
                    blendVsPlain = wrongVsNoAa(inList);
                    blendOk = fin1 == fin0 + 1 && blendDiff == 0 && blendVsPlain > total / 4;
                    bPso = tonemapPso.Get();
                    bBlendSet = false;
                }
                std::printf(
                    "d3d12 multiview gate focus aa deferred blend: deferred vs the game list's image differ=%d "
                    "(blend factor 0.5 vs plain %d) -> %s\n",
                    blendDiff, blendVsPlain, blendOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: written later by a copy=%d, a root "
                    "UAV=%d, predicated=%d (refused with the plain image) -> %s\n",
                    laterCopy ? 1 : 0, rootUav ? 1 : 0, predicated ? 1 : 0,
                    laterCopy && rootUav && predicated ? "FAIL as it must" : "CHECK");
                // (i) the state hooks' cost per call: the same recording with them in and out.
                const auto recordMany = [&]() {
                    const UINT kCalls = 200000;
                    aAlloc->Reset();
                    aList->Reset(aAlloc.Get(), nullptr);
                    aList->SetGraphicsRootSignature(gRoot.Get());
                    const auto t0 = std::chrono::steady_clock::now();
                    for (UINT i = 0; i < kCalls; ++i) {
                        aList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        aList->OMSetStencilRef(i & 255);
                    }
                    const double ns =
                        std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() /
                        (2.0 * kCalls);
                    aList->Close();
                    return ns;
                };
                {  // (the submitting thread's time per frame in the book and our deferred list, these frames)
                    uint64_t la = 0, fa = 0, xa = 0, lb = 0, fb = 0, xb = 0;
                    mv::deferred_counts(la, fa, xa);
                    double book0 = 0, book1 = 0;
                    const double cost0 = mv::deferred_cpu_ms(&book0);
                    for (int k = 0; k < 20; ++k) both(true);
                    const double cost1 = mv::deferred_cpu_ms(&book1);
                    mv::deferred_counts(lb, fb, xb);
                    std::printf(
                        "d3d12 multiview gate focus aa deferred cost: %.3f ms per frame on the submitting thread, "
                        "%.3f of it the book and checks (%llu lists, 2 focus views each, WARP) -> %s\n",
                        (cost1 - cost0) / 20, (book1 - book0) / 20, static_cast<unsigned long long>(lb - la),
                        (book1 - book0) / 20 < 0.05 ? "PASS" : "CHECK");
                }
                double withHooks = 1e9, without = 1e9;
                for (int k = 0; k < 3; ++k) withHooks = std::min(withHooks, recordMany());
                mv::set_focus_aa_for_tests(false, 0);
                for (int k = 0; k < 3; ++k) without = std::min(without, recordMany());
                mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                const double perCall = withHooks - without;
                std::printf(
                    "d3d12 multiview gate focus aa state hook cost: %.1f ns per call (%.1f with the hooks, %.1f "
                    "without; 95k calls/s = %.2f ms/s) -> %s\n",
                    perCall, withHooks, without, perCall * 95000 / 1e6, perCall < 40 ? "PASS" : "CHECK");
                const bool moreOk = matched && released && notRead && afterRuns && laterCopy && rootUav && predicated &&
                                    rtKnown && laterClear && laterDraw && blendOk;
                fake.pattern = nullptr;
                mv::set_focus_upscaler(nullptr, nullptr);
                mv::set_focus_aa_for_tests(false, 0);  // (the shipping hook set again)
                mv::set_stages(mv::kStagePost, false);
                check(
                    deferredOk && unknownRefused && rewriteRefused && simRefused && moreOk &&
                        errors("deferred controls") == 0,
                    "focus aa deferred: through the hooked queue, our list after the game's call draws the final pass "
                    "again with the queued AA in slice 1 (a fake upscaler's pattern reaches the focus image), work "
                    "queued in an earlier call too, a reset list's capture dropped, two threads submitting at once; "
                    "0 debug errors; a texture no barrier set, a descriptor rewritten after recording and a "
                    "simultaneous-access room refused; the image matched in the layer's order; a room released by a "
                    "dropped capture with a job queued (no self-deadlock); a target not read dropped; written later "
                    "(a copy, a clear, a draw), a root UAV and predication refused with the plain image; the blend "
                    "factor replayed");
            }
