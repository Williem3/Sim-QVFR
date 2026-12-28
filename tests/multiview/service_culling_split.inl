// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus culling stages 2 and 3: the split of ACE's draws, the flags pass, quarter-width pairs, texture detail
// per view and the focus ExecuteIndirects.
            // Stage 2, the split: ACE's draws of the culled objects. A stereo pipeline whose per-instance element (the
            // visible instances' centres, a vertex buffer at the culling's output) steps every 2 instances (the eyes),
            // a root SRV of object data; one ExecuteIndirect a command (32-byte stride: the root SRV's address, then
            // DRAW_INDEXED, then 4 bytes of pad), and one direct indexed draw of entry 5's instance.
            constexpr char kObjVs[] = R"(
ByteAddressBuffer objectData : register(t0);
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, float2 centre : CENTRE, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p * asfloat(objectData.Load(0)) + centre, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
            const auto ovs = dxil::compile_hlsl(kObjVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
            D3D12_ROOT_PARAMETER op{};
            op.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            op.Descriptor = {0, 0};
            const std::vector<uint8_t> objBlob =
                serialize({1, &op, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
            ComPtr<ID3D12RootSignature> objRoot;
            r.device->CreateRootSignature(0, objBlob.data(), objBlob.size(), IID_PPV_ARGS(&objRoot));
            const D3D12_INPUT_ELEMENT_DESC oil[2] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"CENTRE", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2}};
            D3D12_GRAPHICS_PIPELINE_STATE_DESC opd = pd;
            opd.pRootSignature = objRoot.Get();
            opd.VS = {ovs.data(), ovs.size()};
            opd.InputLayout = {oil, 2};
            opd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            mv::set_focus_cull(2, 0, plain);  // (its focus-flag twin made with its twin: focus culling on)
            const uint64_t twinsBefore = mv::count(mv::kTwinsMade), flagBefore = mv::focus_cull_counts().flagTwins;
            ComPtr<ID3D12PipelineState> objPso;
            r.device->CreateGraphicsPipelineState(&opd, IID_PPV_ARGS(&objPso));
            const auto twinBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (mv::count(mv::kTwinsMade) == twinsBefore && std::chrono::steady_clock::now() < twinBy)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const bool flagMade = mv::focus_cull_counts().flagTwins > flagBefore;
            D3D12_INDIRECT_ARGUMENT_DESC oad[2] = {};
            oad[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
            oad[0].ShaderResourceView.RootParameterIndex = 0;
            oad[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
            const D3D12_COMMAND_SIGNATURE_DESC osd{32, 2, oad, 0};
            ComPtr<ID3D12CommandSignature> osig;
            r.device->CreateCommandSignature(&osd, objRoot.Get(), IID_PPV_ARGS(&osig));
            const float quad[8] = {-0.05f, -0.05f, -0.05f, 0.05f, 0.05f, -0.05f, 0.05f, 0.05f};
            const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
            const float scale[4] = {3.0f, 0, 0, 0};  // (the squares: the culling's bounds, 0.3 wide)
            ComPtr<ID3D12Resource> quadVb = buffer(up, sizeof(quad), D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   quadIb = buffer(up, sizeof(idx), D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   objData = buffer(up, 256, D3D12_RESOURCE_STATE_GENERIC_READ, false);
            {
                void* q = nullptr;
                quadVb->Map(0, nullptr, &q);
                std::memcpy(q, quad, sizeof(quad));
                quadVb->Unmap(0, nullptr);
                quadIb->Map(0, nullptr, &q);
                std::memcpy(q, idx, sizeof(idx));
                quadIb->Unmap(0, nullptr);
                objData->Map(0, nullptr, &q);
                std::memcpy(q, scale, sizeof(scale));
                objData->Unmap(0, nullptr);
            }
            // The template's objectDataAddress (the object data) and startInstanceLocation (entry c's first instance).
            objectDataVa = objData->GetGPUVirtualAddress();
            // (lst: the list it records into; submit false: left closed for the caller to submit; rectClear: the colour
            // cleared over the left eye only, no draws)
            bool rectClear = false;
            // (ghostFrame: the spray ghost's frame: colour and depth cleared over the left eye only, one draw of no
            // instances: a widened flags pass that writes nothing where its quarter pair didn't reach)
            bool ghostFrame = false;
            auto drawsInto = [&](ID3D12CommandAllocator* alloc, ID3D12GraphicsCommandList* lst, bool submit) {
                alloc->Reset();
                lst->Reset(alloc, objPso.Get());
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {instances.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
                lst->ResourceBarrier(1, &b);
                const float clear[4] = {-1, -1, -1, -1};
                lst->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                const D3D12_RECT pair{0, 0, LONG(kEye), LONG(kEye)};
                const bool rects = rectClear || ghostFrame;
                lst->ClearRenderTargetView(rtv, clear, rects ? 1 : 0, rects ? &pair : nullptr);
                lst->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ghostFrame ? 1 : 0,
                                           ghostFrame ? &pair : nullptr);
                lst->SetGraphicsRootSignature(objRoot.Get());
                lst->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                lst->RSSetScissorRects(2, sc);
                lst->RSSetViewports(2, v);
                lst->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{quadVb->GetGPUVirtualAddress(), sizeof(quad), 8},
                                                          {instances->GetGPUVirtualAddress(), 1024, 8}};
                lst->IASetVertexBuffers(0, 2, vbvs);
                const D3D12_INDEX_BUFFER_VIEW ibv{quadIb->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
                lst->IASetIndexBuffer(&ibv);
                for (UINT c = 0; c < 4 && !rects; ++c)
                    lst->ExecuteIndirect(osig.Get(), 1, commands.Get(), c * 32, nullptr, 0);
                // (root arguments an ExecuteIndirect set are undefined after it: set again, as a game must)
                lst->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                if (!rects) lst->DrawIndexedInstanced(6, 2, 0, 0, 20);  // (entry 5's instance, a direct stereo draw)
                if (ghostFrame) lst->DrawIndexedInstanced(6, 0, 0, 0, 20);  // (the pass's first draw, drawing nothing)
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                lst->ResourceBarrier(1, &b);
                lst->Close();
                if (!submit) return;
                ID3D12CommandList* lists[] = {lst};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            auto draws = [&]() { drawsInto(r.allocator.Get(), r.list.Get(), true); };
            struct Picture {
                std::vector<float> s0, s1;
                int errors;
            };
            double picDensity = 1.0;  // (the focus textures' case: 3, past what the eye holds)
            auto picture = [&](uint32_t mode, uint32_t proof, const mv::FocusCullTest& t, const char* what) {
                mv::set_focus_cull(mode, proof, t);
                for (int frame = 0; frame < 2; ++frame) {  // (a second frame: the first may still learn)
                    visibility(false);                     // (one frame: its culling, then its draws)
                    draws();
                    mv::frame_from(g, picDensity, 0);
                }
                return Picture{read_slice(r, colour.Get(), 0), read_slice(r, colour.Get(), 1), errors(what)};
            };
            auto differ = [](const std::vector<float>& a, const std::vector<float>& b) {
                int n = 0;
                for (size_t i = 0; i < a.size() && i < b.size(); ++i) n += a[i] != b[i] ? 1 : 0;
                return n + static_cast<int>(a.size() != b.size());
            };
            auto drawn = [](const std::vector<float>& a) {
                int n = 0;
                for (size_t i = 0; i < a.size(); i += 4) n += a[i] != -1.0f ? 1 : 0;
                return n;
            };
            picture(0, 0, plain, "split: warm-up");  // (doubling on, its twins bound once)
            const Picture doubledRoute = picture(0, 0, plain, "split: the doubled route");
            const mv::FocusCullCounts sc0 = mv::focus_cull_counts();
            const Picture split = picture(2, 0, plain, "split: every stereo draw split");
            const mv::FocusCullCounts sc1 = mv::focus_cull_counts();
            const int sd0 = differ(doubledRoute.s0, split.s0), sd1 = differ(doubledRoute.s1, split.s1);
            const bool splitOk = flagMade && sd0 == 0 && sd1 == 0 && drawn(split.s1) > 0 && drawn(split.s0) > 0 &&
                                 sc1.splitIndirect - sc0.splitIndirect == 8 && sc1.splitDraws - sc0.splitDraws == 2 &&
                                 sc1.splitBlocked == sc0.splitBlocked && doubledRoute.errors == 0 && split.errors == 0;
            std::printf(
                "d3d12 multiview gate FC2 split: flag twin=%d; slice 0 differs %d, slice 1 differs %d from the doubled "
                "route (drawn %d/%d px); split ExecuteIndirects=%llu draws=%llu left=%llu; errors=%d/%d -> %s\n",
                flagMade, sd0, sd1, drawn(split.s0), drawn(split.s1),
                static_cast<unsigned long long>(sc1.splitIndirect - sc0.splitIndirect),
                static_cast<unsigned long long>(sc1.splitDraws - sc0.splitDraws),
                static_cast<unsigned long long>(sc1.splitBlocked - sc0.splitBlocked), doubledRoute.errors, split.errors,
                splitOk ? "PASS" : "CHECK (the split's picture differs from the doubled route's)");
            check(splitOk,
                  "focus cull stage 2: every stereo draw split (eyes by the game's pipeline, focus views by its flag "
                  "twin) draws both slices as the doubled route");
            mv::FocusCullTest noFocus = plain;
            noFocus.noFocusDraw = true;
            const Picture holes = picture(2, 0, noFocus, "split control: no focus call");
            const int dh = differ(doubledRoute.s1, holes.s1);
            std::printf("d3d12 multiview gate FC2 split control: the focus call left out, slice 1 differs %d -> %s\n",
                        dh, dh > 0 ? "FAIL as it must" : "CHECK (slice 1 matched without its focus draws)");
            check(dh > 0, "focus cull stage 2 control: without the flag twin's call the focus views stay empty");
            // ACE's flags pass (here every stereo pass taken as one: this atlas is too small for a quarter pair, the
            // widening itself has its own gate). With ace_multiview_flags_eyes_game=1 (no focus culling) its draws are
            // split: the eyes by the game's pipeline, the focus views by the flag twin; both slices as the doubled
            // route. Control: 0, the doubled twin draws them (nothing split). Then the game's clear over the left eye
            // only, no draws: the target cleared whole; control: the rect clear as the game made it keeps last frame's
            // right eye (a widened flags target's right half: older frames' car shapes).
            {
                mv::set_flags_test_all(true);
                mv::set_flags_eyes_game(true);
                const uint64_t f0 = mv::flags_counts().splitDraws;
                const Picture flagsSplit = picture(0, 0, plain, "flags: split");
                const uint64_t f1 = mv::flags_counts().splitDraws;
                mv::set_flags_eyes_game(false);
                const Picture flagsTwin = picture(0, 0, plain, "flags: doubled (control)");
                const uint64_t f2 = mv::flags_counts().splitDraws;
                mv::set_flags_eyes_game(true);
                const int fs0 = differ(doubledRoute.s0, flagsSplit.s0), fs1 = differ(doubledRoute.s1, flagsSplit.s1);
                const bool flagsOk = flagMade && f1 - f0 == 10 && fs0 == 0 && fs1 == 0 && drawn(flagsSplit.s0) > 0 &&
                                     flagsSplit.errors == 0;
                std::printf(
                    "d3d12 multiview gate flags eyes: split draws=%llu of 10; slice 0 differs %d, slice 1 differs %d "
                    "from the doubled route (drawn %d px) errors=%d -> %s\n",
                    static_cast<unsigned long long>(f1 - f0), fs0, fs1, drawn(flagsSplit.s0), flagsSplit.errors,
                    flagsOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags eyes control: ace_multiview_flags_eyes_game=0, split draws=%llu (the "
                    "doubled twin drew them; slice 0 differs %d from the doubled route on WARP) -> %s\n",
                    static_cast<unsigned long long>(f2 - f1), differ(doubledRoute.s0, flagsTwin.s0),
                    f2 == f1 ? "FAIL as it must" : "CHECK (split anyway)");
                check(flagsOk, "flags: a widened flags pass's eyes by the game's pipeline, focus by the flag twin");
                check(f2 == f1, "flags control: off, the doubled twin draws the flags pass");
                auto staleRight = [&](bool wholeClear) {
                    mv::set_flags_rect_clear(wholeClear);
                    picture(0, 0, plain, "flags: drawn");
                    rectClear = true;
                    draws();
                    rectClear = false;
                    mv::frame_from(g, 1.0, 0);
                    const std::vector<float> s0 = read_slice(r, colour.Get(), 0);
                    int right = 0;  // (pixels of the right half not the clear colour)
                    for (size_t i = 0; i < s0.size(); i += 4)
                        right += (i / 4) % kAtlasW >= kEye && s0[i] != -1.0f ? 1 : 0;
                    mv::set_flags_rect_clear(true);
                    return right;
                };
                const uint64_t rc0 = mv::flags_counts().rectClears;
                const int stale = staleRight(true);
                const uint64_t rc1 = mv::flags_counts().rectClears;
                const int staleCtl = staleRight(false);
                std::printf(
                    "d3d12 multiview gate flags rect clear: the left eye's rect cleared, right half left drawn %d px, "
                    "clears widened %llu -> %s\n",
                    stale, static_cast<unsigned long long>(rc1 - rc0), stale == 0 && rc1 > rc0 ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags rect clear control: the rect as the game made it, right half "
                    "left drawn %d px -> %s\n",
                    staleCtl, staleCtl > 0 ? "FAIL as it must" : "CHECK (nothing left: the gate can't tell)");
                check(stale == 0 && rc1 > rc0, "flags: a rect clear of a widened flags target clears the halves too");
                check(staleCtl > 0, "flags control: the game's rect clear alone leaves last frame's right half");
                // The spray ghost's whole clear (ace_multiview_flags_whole_clear): the RTV rect fix off, so only it
                // can clear the halves. A frame clears colour and depth over the left eye only (RTV and DSV rect
                // clears) and draws nothing: with it the flags room and its depth are cleared whole at the pass's
                // first draw (the game's clear values) and the DSV rect clear made whole; control, off: last frame's
                // right half stays (today's code).
                auto ghostRight = [&](bool whole) {
                    mv::set_flags_rect_clear(false);
                    mv::set_flags_fixes(whole, false);
                    picture(0, 0, plain, "flags ghost: drawn");
                    ghostFrame = true;
                    draws();
                    ghostFrame = false;
                    mv::frame_from(g, 1.0, 0);
                    const std::vector<float> s0 = read_slice(r, colour.Get(), 0), s1 = read_slice(r, colour.Get(), 1);
                    int right = 0, slice1 = 0;  // (texels not the clear colour: the right half of slice 0; slice 1)
                    for (size_t i = 0; i < s0.size(); i += 4)
                        right += (i / 4) % kAtlasW >= kEye && s0[i] != -1.0f ? 1 : 0;
                    for (size_t i = 0; i < s1.size(); i += 4) slice1 += s1[i] != -1.0f ? 1 : 0;
                    mv::set_flags_fixes(false, false);
                    mv::set_flags_rect_clear(true);
                    return std::pair<int, int>{right, slice1};
                };
                const mv::GhostCounts gc0 = mv::ghost_counts();
                const std::pair<int, int> ghostFixed = ghostRight(true);
                const mv::GhostCounts gc1 = mv::ghost_counts();
                const std::pair<int, int> ghostCtl = ghostRight(false);
                const mv::GhostCounts gc2 = mv::ghost_counts();
                const int ghostErrors = errors("flags ghost: whole clear");
                const bool ghostOk = ghostFixed.first == 0 && ghostFixed.second == 0 &&
                                     gc1.wholeClears > gc0.wholeClears && gc1.dsvWhole > gc0.dsvWhole &&
                                     ghostErrors == 0;
                std::printf(
                    "d3d12 multiview gate flags whole clear: quarter-area clears and no draw: the right half left "
                    "drawn %d px, slice 1 %d px; whole clears %llu, DSV rect clears made whole %llu, errors=%d -> %s\n",
                    ghostFixed.first, ghostFixed.second,
                    static_cast<unsigned long long>(gc1.wholeClears - gc0.wholeClears),
                    static_cast<unsigned long long>(gc1.dsvWhole - gc0.dsvWhole), ghostErrors,
                    ghostOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags whole clear control: off (today's code), the right half left drawn %d "
                    "px, whole clears %llu -> %s\n",
                    ghostCtl.first, static_cast<unsigned long long>(gc2.wholeClears - gc1.wholeClears),
                    ghostCtl.first > 0 && gc2.wholeClears == gc1.wholeClears
                        ? "FAIL as it must"
                        : "CHECK (nothing left: the gate can't tell)");
                check(ghostOk,
                      "flags whole clear: a widened flags room with a quarter-area clear keeps no older frame");
                check(ghostCtl.first > 0 && gc2.wholeClears == gc1.wholeClears,
                      "flags whole clear control: off, the quarter-area clear leaves last frame's right half");
                // ace_multiview_flags_two_viewports: the flags pass keeps the game's two viewports, the four bound
                // only around its focus draws: both slices as the doubled route. Control: the four not bound around
                // them, the focus views drawn with two viewports: slice 1 differs.
                mv::set_flags_fixes(false, true);
                const mv::GhostCounts tv0 = mv::ghost_counts();
                const Picture twoVp = picture(0, 0, plain, "flags: two viewports");
                const mv::GhostCounts tv1 = mv::ghost_counts();
                mv::set_four_around_test(true);
                const Picture twoVpCtl = picture(0, 0, plain, "flags: two viewports, no four (control)");
                mv::set_four_around_test(false);
                mv::set_flags_fixes(false, false);
                const int tv0d = differ(doubledRoute.s0, twoVp.s0), tv1d = differ(doubledRoute.s1, twoVp.s1);
                const int tvCtl = differ(doubledRoute.s1, twoVpCtl.s1);
                const bool tvOk = tv0d == 0 && tv1d == 0 && drawn(twoVp.s1) > 0 && tv1.twoVpPasses > tv0.twoVpPasses &&
                                  twoVp.errors == 0;
                std::printf(
                    "d3d12 multiview gate flags two viewports: passes %llu; slice 0 differs %d, slice 1 differs %d "
                    "from the doubled route (drawn %d px) errors=%d -> %s\n",
                    static_cast<unsigned long long>(tv1.twoVpPasses - tv0.twoVpPasses), tv0d, tv1d, drawn(twoVp.s1),
                    twoVp.errors, tvOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags two viewports control: the four not bound around the focus draws, "
                    "slice 1 differs %d -> %s\n",
                    tvCtl, tvCtl > 0 ? "FAIL as it must" : "CHECK (slice 1 matched without the four)");
                check(tvOk,
                      "flags two viewports: a widened flags pass with the game's two draws both slices as before");
                check(tvCtl > 0, "flags two viewports control: the focus draws need the four bound around them");
                // The ghost probe on (its windows' copies, the scene depth by our copy or compute, its audit): frames
                // of widened flags passes on WARP write nothing of ours into slice 0 of a room, raise no debug error,
                // and the probe takes its copies. Control: a write of ours into slice 0 (as a slice copy would make
                // it) is counted, one into slice 1 isn't.
                {
                    mv::set_ghost_probe(true);
                    const mv::GhostCounts a0 = mv::ghost_counts();
                    int probeErrors = 0;
                    for (int i = 0; i < 12; ++i)
                        probeErrors += picture(0, 0, plain, "flags: the ghost probe on").errors;
                    const mv::GhostCounts a1 = mv::ghost_counts();
                    mv::ghost_audit_test(colour.Get(), 1);  // (slice 1: one mip, two slices)
                    const mv::GhostCounts a2 = mv::ghost_counts();
                    mv::ghost_audit_test(colour.Get(), 0);
                    const mv::GhostCounts a3 = mv::ghost_counts();
                    mv::set_ghost_probe(false);
                    Sleep(300);  // (a window's comparison on its own thread, if one was running)
                    const bool auditOk = a1.slice0Ours == a0.slice0Ours && a1.shots > a0.shots && probeErrors == 0 &&
                                         a2.slice0Ours == a1.slice0Ours;
                    std::printf(
                        "d3d12 multiview gate ghost slice 0 audit WARP: 12 frames with the probe on, our writes to "
                        "slice 0 %llu, the probe's copies %llu, a slice-1 write counted %llu, errors=%d -> %s\n",
                        static_cast<unsigned long long>(a1.slice0Ours - a0.slice0Ours),
                        static_cast<unsigned long long>(a1.shots - a0.shots),
                        static_cast<unsigned long long>(a2.slice0Ours - a1.slice0Ours), probeErrors,
                        auditOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate ghost slice 0 audit WARP control: a write of ours into slice 0, counted "
                        "%llu (the \"none\" verdict) -> %s\n",
                        static_cast<unsigned long long>(a3.slice0Ours - a2.slice0Ours),
                        a3.slice0Ours > a2.slice0Ours ? "FAIL as it must" : "CHECK (not counted: the audit is blind)");
                    check(auditOk, "ghost probe: on WARP, no write of ours into slice 0, its copies taken, no error");
                    check(a3.slice0Ours > a2.slice0Ours, "ghost probe control: a slice-0 write of ours is counted");
                }
                mv::set_flags_test_all(false);
            }
            // A quarter-width stereo pair into a target that isn't a room (4 x 64 px wide: not the atlas's size), set
            // before the target is bound (ACE's order): widened through the hooks to the target's halves, so a draw
            // into viewport 0 covers x 0-127. Control: the switch off (the code before this: a non-room target never
            // widened) leaves viewport 0 at x 0-63.
            {
                constexpr UINT kPlainW = 4 * kEye;
                mv::set_quarter_widen_test(true);
                const uint64_t rooms0 = mv::count(mv::kRoomTextures);
                D3D12_RESOURCE_DESC pdsc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                         0,
                                         kPlainW,
                                         kEye,
                                         1,
                                         1,
                                         DXGI_FORMAT_R32G32B32A32_FLOAT,
                                         {1, 0},
                                         D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
                ComPtr<ID3D12Resource> plainTex;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pdsc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&plainTex));
                const bool notRoom = plainTex && mv::count(mv::kRoomTextures) == rooms0;
                ComPtr<ID3D12DescriptorHeap> prh;
                const D3D12_DESCRIPTOR_HEAP_DESC phd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                r.device->CreateDescriptorHeap(&phd, IID_PPV_ARGS(&prh));
                const D3D12_CPU_DESCRIPTOR_HANDLE prtv = prh->GetCPUDescriptorHandleForHeapStart();
                r.device->CreateRenderTargetView(plainTex.Get(), nullptr, prtv);
                std::string perr;
                const auto pvs =
                    dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &perr);
                const auto pps =
                    dxil::compile_hlsl(kPixel, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &perr);
                D3D12_INPUT_ELEMENT_DESC pl[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
                D3D12_GRAPHICS_PIPELINE_STATE_DESC ppd{};
                ppd.pRootSignature = root.Get();
                ppd.VS = {pvs.data(), pvs.size()};
                ppd.PS = {pps.data(), pps.size()};
                ppd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                ppd.SampleMask = UINT_MAX;
                ppd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                ppd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                ppd.RasterizerState.DepthClipEnable = TRUE;
                ppd.InputLayout = {pl, 1};
                ppd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                ppd.NumRenderTargets = 1;
                ppd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
                ppd.SampleDesc.Count = 1;
                ComPtr<ID3D12PipelineState> ppso;
                r.device->CreateGraphicsPipelineState(&ppd, IID_PPV_ARGS(&ppso));
                const float full[8] = {-1, -1, -1, 1, 1, -1, 1, 1};
                ComPtr<ID3D12Resource> fullVb = buffer(up, sizeof(full), D3D12_RESOURCE_STATE_GENERIC_READ, false);
                {
                    void* q = nullptr;
                    fullVb->Map(0, nullptr, &q);
                    std::memcpy(q, full, sizeof(full));
                    fullVb->Unmap(0, nullptr);
                }
                const UINT ppitch = kPlainW * 16;  // (4096: 256-aligned)
                const D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
                const D3D12_RESOURCE_DESC bdsc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                               0,
                                               UINT64(ppitch) * kEye,
                                               1,
                                               1,
                                               1,
                                               DXGI_FORMAT_UNKNOWN,
                                               {1, 0},
                                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                               D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> pback;
                r.device->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &bdsc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&pback));
                // The pair drawn (viewport 0 only: this pipeline writes no viewport index), then the columns of row 32
                // drawn: [0, 64), [64, 128), [128, 256).
                struct Cols {
                    int a = 0, b = 0, c = 0;
                };
                auto plainDraw = [&]() {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), ppso.Get());
                    const D3D12_VIEWPORT qv[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                                  {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                    const D3D12_RECT qs[2] = {{0, 0, LONG(kEye), LONG(kEye)},
                                              {LONG(kEye), 0, LONG(2 * kEye), LONG(kEye)}};
                    r.list->RSSetViewports(2, qv);  // (before the target: ACE's order)
                    r.list->RSSetScissorRects(2, qs);
                    const float clear[4] = {-1, -1, -1, -1};
                    r.list->OMSetRenderTargets(1, &prtv, FALSE, nullptr);
                    r.list->ClearRenderTargetView(prtv, clear, 0, nullptr);
                    r.list->SetGraphicsRootSignature(root.Get());
                    const float zero[4] = {};
                    r.list->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
                    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    const D3D12_VERTEX_BUFFER_VIEW fv{fullVb->GetGPUVirtualAddress(), sizeof(full), 8};
                    r.list->IASetVertexBuffers(0, 1, &fv);
                    r.list->DrawInstanced(4, 1, 0, 0);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {plainTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(1, &b);
                    D3D12_TEXTURE_COPY_LOCATION dst{pback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kPlainW, kEye, 1, ppitch};
                    D3D12_TEXTURE_COPY_LOCATION src{plainTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    r.list->ResourceBarrier(1, &b);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    Cols c;
                    void* p = nullptr;
                    pback->Map(0, nullptr, &p);
                    const float* row = reinterpret_cast<const float*>(static_cast<uint8_t*>(p) + 32 * ppitch);
                    for (UINT x = 0; x < kPlainW; ++x) {
                        const bool on = row[x * 4] != -1.0f;
                        (x < kEye ? c.a : x < 2 * kEye ? c.b : c.c) += on ? 1 : 0;
                    }
                    pback->Unmap(0, nullptr);
                    return c;
                };
                const uint64_t w0 = mv::flags_counts().plainWidened;
                const Cols wide = plainDraw();
                const uint64_t w1 = mv::flags_counts().plainWidened;
                const int wideErrors = errors("flags width plain: widened");
                mv::set_rain_switches(false, true);
                const Cols narrow = plainDraw();
                mv::set_rain_switches(true, true);
                const int narrowErrors = errors("flags width plain: control");
                mv::set_quarter_widen_test(false);
                const bool wideOk = notRoom && wide.a == int(kEye) && wide.b == int(kEye) && wide.c == 0 &&
                                    w1 - w0 == 1 && wideErrors == 0;
                std::printf(
                    "d3d12 multiview gate flags width plain WARP: not a room=%d; viewport 0 drew x 0-63: %d px, "
                    "64-127: %d px, 128-255: %d px; widened pairs %llu; errors=%d -> %s\n",
                    notRoom, wide.a, wide.b, wide.c, static_cast<unsigned long long>(w1 - w0), wideErrors,
                    wideOk ? "PASS" : "CHECK (the pair into a non-room target not widened to its halves)");
                const bool narrowMiss = narrow.a == int(kEye) && narrow.b == 0 && narrowErrors == 0;
                std::printf(
                    "d3d12 multiview gate flags width plain WARP control: widening off, x 0-63: %d px, 64-127: %d px "
                    "-> %s\n",
                    narrow.a, narrow.b, narrowMiss ? "FAIL as it must" : "CHECK (the control drew past the quarter)");
                check(wideOk, "flags width: a quarter pair into a target that isn't a room widened through the hooks");
                check(narrowMiss, "flags width control: off, the pair stays a quarter of the target");
            }
            // Texture detail per view in a split list: the eyes drawn by the focus-flag twin with its flag-0 constants
            // (every stereo draw alike) must give the game's eyes exactly (positions, targets), and the focus views
            // as before; the eye calls counted. (This pipeline's twins carry no bias: the picture is the game's.)
            {
                mv::set_periphery_mip_twins(true);
                mv::set_periphery_mip(1.0f);
                const mv::PeripheryMipCounts m0 = mv::periphery_mip_counts();
                const Picture eyesByTwin = picture(2, 0, plain, "split: the eyes by the flag twin");
                const mv::PeripheryMipCounts m1 = mv::periphery_mip_counts();
                mv::set_periphery_mip_twins(false);
                mv::set_periphery_mip(0.0f);
                const int ed0 = differ(doubledRoute.s0, eyesByTwin.s0), ed1 = differ(doubledRoute.s1, eyesByTwin.s1);
                const uint64_t eyeCalls = m1.eyeDraws - m0.eyeDraws;
                const bool eyesOk =
                    ed0 == 0 && ed1 == 0 && drawn(eyesByTwin.s0) > 0 && eyeCalls == 10 && eyesByTwin.errors == 0;
                std::printf(
                    "d3d12 multiview gate periphery-mip split: eyes by the flag twin calls=%llu; slice 0 differs %d, "
                    "slice 1 differs %d from the doubled route (drawn %d px); errors=%d -> %s\n",
                    static_cast<unsigned long long>(eyeCalls), ed0, ed1, drawn(eyesByTwin.s0), eyesByTwin.errors,
                    eyesOk ? "PASS" : "CHECK (the flag twin's eyes differ from the game's)");
                check(eyesOk, "periphery mip: a split list's eyes drawn by the focus-flag twin match the game's eyes");
                const mv::PeripheryMipCounts m2 = mv::periphery_mip_counts();
                const Picture gameEyes = picture(2, 0, plain, "split: the eyes by the game's pipeline (opt-in off)");
                const uint64_t offCalls = mv::periphery_mip_counts().eyeDraws - m2.eyeDraws;
                std::printf(
                    "d3d12 multiview gate periphery-mip split control: opt-in off, eyes by the flag twin calls=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(offCalls),
                    offCalls == 0 && gameEyes.errors == 0 ? "FAIL as it must" : "CHECK (the twin drew eyes while off)");
                check(offCalls == 0, "periphery mip control: without the opt-in the game's pipeline draws the eyes");
                // The opt-in with the player's detail at 0 (the game's): the eyes by the game's pipeline, as before
                // the opt-in (the flag twin's mask reads and position remap never run in the eyes for nothing).
                // Control: the bias at 1, the eyes by the flag twin.
                mv::set_periphery_mip_twins(true);
                mv::set_periphery_mip(0.0f);
                const mv::PeripheryMipCounts z0 = mv::periphery_mip_counts();
                const Picture zeroBias = picture(2, 0, plain, "split: the opt-in, the bias 0");
                const uint64_t zeroCalls = mv::periphery_mip_counts().eyeDraws - z0.eyeDraws;
                mv::set_periphery_mip(1.0f);
                const mv::PeripheryMipCounts z1 = mv::periphery_mip_counts();
                const Picture oneBias = picture(2, 0, plain, "split: the opt-in, the bias 1");
                const uint64_t oneCalls = mv::periphery_mip_counts().eyeDraws - z1.eyeDraws;
                mv::set_periphery_mip_twins(false);
                mv::set_periphery_mip(0.0f);
                const int zd0 = differ(doubledRoute.s0, zeroBias.s0), zd1 = differ(doubledRoute.s1, zeroBias.s1);
                const bool zeroOk = zeroCalls == 0 && zd0 == 0 && zd1 == 0 && zeroBias.errors == 0;
                std::printf(
                    "d3d12 multiview gate periphery-mip bias 0: the opt-in on, eyes by the flag twin calls=%llu; slice "
                    "0 differs %d, slice 1 differs %d -> %s\n",
                    static_cast<unsigned long long>(zeroCalls), zd0, zd1,
                    zeroOk ? "PASS" : "CHECK (the flag twin drew the eyes with no bias)");
                std::printf(
                    "d3d12 multiview gate periphery-mip bias 0 control: the bias 1, eyes by the flag twin calls=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(oneCalls),
                    oneCalls > 0 && oneBias.errors == 0 ? "FAIL as it must" : "CHECK (no eye drawn by the twin)");
                check(zeroOk && oneCalls > 0,
                      "periphery mip: the eyes of a split list by the game's pipeline unless the bias isn't 0");
            }
            // Stage 3: the split's focus ExecuteIndirects from our culled commands, the visible instances' vertex buffer
            // moved to ours. C (outside both focus boxes) is culled for them and never shows there: both slices as the
            // doubled route's. Control: a margin of 0.5 loses the straddling B from the focus views.
            const mv::FocusCullCounts cc0 = mv::focus_cull_counts();
            const Picture culled = picture(1, 2, plain, "stage 3: the focus views from our culled commands");
            const mv::FocusCullCounts cc1 = mv::focus_cull_counts(true);
            const int cd0 = differ(doubledRoute.s0, culled.s0), cd1 = differ(doubledRoute.s1, culled.s1);
            auto at3 = [](const std::vector<uint32_t>& v, size_t i) { return i < v.size() ? v[i] : 0xFFFFFFFFu; };
            const bool culledOk = cd0 == 0 && cd1 == 0 && drawn(culled.s1) > 0 &&
                                  cc1.splitCulled - cc0.splitCulled == 8 && at3(cc1.ourCounts, 2) == 0 &&
                                  at3(cc1.gameCounts, 2) == 2 && cc1.greater == 0 && culled.errors == 0;
            std::printf(
                "d3d12 multiview gate FC3 culled: slice 0 differs %d, slice 1 differs %d from the doubled route (drawn "
                "%d px in slice 1); focus ExecuteIndirects from our commands=%llu; outside the box ours/game %u/%u; "
                "errors=%d -> %s\n",
                cd0, cd1, drawn(culled.s1), static_cast<unsigned long long>(cc1.splitCulled - cc0.splitCulled),
                at3(cc1.ourCounts, 2), at3(cc1.gameCounts, 2), culled.errors,
                culledOk ? "PASS" : "CHECK (the culled focus views differ, or the culling didn't feed them)");
            check(culledOk,
                  "focus cull stage 3: the focus ExecuteIndirects drawn from our culled commands give both slices as "
                  "the doubled route, the object outside the boxes culled for them");
            mv::FocusCullTest narrowTest = plain;
            narrowTest.margin = 0.5f;
            const Picture lost = picture(1, 2, narrowTest, "stage 3 control: margin 0.5");
            const int ld1 = differ(doubledRoute.s1, lost.s1), ld0 = differ(doubledRoute.s0, lost.s0);
            std::printf("d3d12 multiview gate FC3 culled control margin 0.5: slice 1 differs %d (slice 0 %d) -> %s\n",
                        ld1, ld0,
                        ld1 > 0 && ld0 == 0 ? "FAIL as it must" : "CHECK (the straddler survived half a box)");
            check(ld1 > 0 && ld0 == 0,
                  "focus cull stage 3 control: half a box loses the straddler from the focus views");
