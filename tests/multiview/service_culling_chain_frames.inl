// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. ACE's whole culling chain frame by frame with its controls and setup guards, and arguments written by
// another list.
                // How a frame of the chain is recorded (each a variation the gates below ask for).
                struct How {
                    bool clearCounts = false;             // a UAV clear of the counts instead of the template copy
                    bool hiZ = false;                     // the first pipeline's dispatches by the Hi-Z culling
                    bool indirect = false;                // the first culling dispatched by ExecuteIndirect
                    bool actor = false;                   // an actor-culling-shaped pipeline writes the counts first
                    bool immediate = false;               // a WriteBufferImmediate into the commands after the finalize
                    ID3D12PipelineState* post = nullptr;  // the bindless pass (null: bindPso)
                };
                D3D12_INDIRECT_ARGUMENT_DESC dad{};
                dad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                const D3D12_COMMAND_SIGNATURE_DESC dsd{12, 1, &dad, 0};
                ComPtr<ID3D12CommandSignature> dispatchSig, sig20;
                r.device->CreateCommandSignature(&dsd, nullptr, IID_PPV_ARGS(&dispatchSig));
                D3D12_INDIRECT_ARGUMENT_DESC d20{};
                d20.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                const D3D12_COMMAND_SIGNATURE_DESC s20{20, 1, &d20, 0};
                r.device->CreateCommandSignature(&s20, nullptr, IID_PPV_ARGS(&sig20));
                ComPtr<ID3D12CommandAllocator> sceneAlloc, postAlloc;
                ComPtr<ID3D12GraphicsCommandList> sceneList, postList;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sceneAlloc));
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&postAlloc));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sceneAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&sceneList));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, postAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&postList));
                sceneList->Close();
                postList->Close();
                auto chain_vis = [&](const ChainSet& st, const How& how) {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                        r.list->ResourceBarrier(1, &b);
                    };
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    r.list->SetDescriptorHeaps(1, heaps);
                    if (how.clearCounts) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE c{cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr};
                        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                        uv.Format = DXGI_FORMAT_R32_UINT;
                        uv.Buffer = {0, 8, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                        r.device->CreateUnorderedAccessView(st.counts.Get(), nullptr, &uv, c);
                        r.device->CreateUnorderedAccessView(st.counts.Get(), nullptr, &uv, cpuAt(17));
                        const UINT zero[4] = {};
                        r.list->ClearUnorderedAccessViewUint(gpuAt(17), c, st.counts.Get(), zero, 0, nullptr);
                        D3D12_RESOURCE_BARRIER ub{};
                        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        ub.UAV.pResource = st.counts.Get();
                        r.list->ResourceBarrier(1, &ub);
                    } else {
                        move(st.counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(st.counts.Get(), 0, templ2.Get(), 0, 32);  // (part of them)
                        move(st.counts.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    for (ID3D12Resource* cmd : {st.commands.Get(), st.commands20.Get()})
                        move(cmd, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                    r.list->CopyBufferRegion(st.commands.Get(), 0, templ2.Get(), 256, 256);
                    r.list->CopyBufferRegion(st.commands20.Get(), 0, templ2.Get(), 512, 160);
                    for (ID3D12Resource* cmd : {st.commands.Get(), st.commands20.Get()})
                        move(cmd, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    move(st.instances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    if (how.actor) {  // (ACE's GPU actor culling's shape: writes the counts we follow)
                        r.list->SetComputeRootSignature(actorRoot.Get());
                        r.list->SetPipelineState(actorPso.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(st.base + 1));
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(18));
                        r.list->Dispatch(1, 1, 1);
                        D3D12_RESOURCE_BARRIER ub{};
                        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        r.list->ResourceBarrier(1, &ub);
                    }
                    uint32_t k54[54] = {};
                    const float one = 1.0f;
                    for (int i = 0; i < 4; ++i) {
                        std::memcpy(&k54[5 * i], &one, 4);
                        std::memcpy(&k54[28 + 5 * i], &one, 4);
                    }
                    auto bind = [&](ID3D12RootSignature* root, ID3D12PipelineState* pso, UINT extra) {
                        r.list->SetComputeRootSignature(root);
                        r.list->SetPipelineState(pso);
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(0));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(st.base));
                        r.list->SetComputeRootDescriptorTable(3, gpuAt(st.base + 1));
                        r.list->SetComputeRootDescriptorTable(4, gpuAt(3));
                        if (extra >= 2) {
                            r.list->SetComputeRootDescriptorTable(5, gpuAt(5));
                            r.list->SetComputeRootDescriptorTable(6, gpuAt(5));
                        }
                        if (extra >= 3) r.list->SetComputeRootDescriptorTable(7, gpuAt(61));
                    };
                    // (tupleBase, dual) for the first pipeline's eight, then the second's two
                    const uint32_t runs[10][2] = {{0, 1}, {4, 0}, {4, 1}, {0, 0}, {4, 0},
                                                  {0, 1}, {2, 0}, {0, 0}, {0, 0}, {4, 0}};
                    for (int i = 0; i < 10; ++i) {
                        if (i == 0)
                            how.hiZ ? bind(hizRoot.Get(), hizPso.Get(), 3) : bind(cullRoot.Get(), cullPso.Get(), 0);
                        if (i == 8) bind(cull2Root.Get(), cull2Pso.Get(), 2);
                        k54[22] = runs[i][0], k54[23] = 1 + i, k54[49] = runs[i][1], k54[52] = runs[i][1];
                        r.list->SetComputeRoot32BitConstants(0, 54, k54, 0);
                        if (i == 0 && how.indirect)
                            r.list->ExecuteIndirect(dispatchSig.Get(), 1, dispatchArgs.Get(), 0, nullptr, 0);
                        else
                            r.list->Dispatch(1, 1, 1);
                    }
                    D3D12_RESOURCE_BARRIER ub{};
                    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // (no resource: every UAV write before it)
                    r.list->ResourceBarrier(1, &ub);
                    move(st.counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    r.list->SetComputeRootSignature(finRoot.Get());
                    r.list->SetPipelineState(finPso.Get());
                    r.list->SetComputeRootDescriptorTable(0, gpuAt(0));
                    r.list->SetComputeRootDescriptorTable(1, gpuAt(st.base + 2));
                    r.list->SetComputeRootDescriptorTable(2, gpuAt(19));
                    r.list->SetComputeRootDescriptorTable(3, gpuAt(st.base + 3));
                    r.list->Dispatch(1, 1, 1);
                    r.list->SetPipelineState(fin20Pso.Get());
                    r.list->SetComputeRootDescriptorTable(3, gpuAt(st.base + 4));
                    r.list->Dispatch(1, 1, 1);
                    ComPtr<ID3D12GraphicsCommandList2> l2;
                    if (how.immediate && SUCCEEDED(r.list.As(&l2))) {
                        move(st.commands.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp{st.commands->GetGPUVirtualAddress() + 12, 2};
                        l2->WriteBufferImmediate(1, &wp, nullptr);
                        move(st.commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    for (ID3D12Resource* cmd : {st.commands.Get(), st.commands20.Get()})
                        move(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    move(st.instances.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    move(st.counts.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    r.list->Close();
                };
                auto chain_scene = [&](const ChainSet& st) {
                    sceneAlloc->Reset();
                    sceneList->Reset(sceneAlloc.Get(), objPso.Get());
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {st.instances.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
                    sceneList->ResourceBarrier(1, &b);
                    const float clear[4] = {-1, -1, -1, -1};
                    sceneList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                    sceneList->ClearRenderTargetView(rtv, clear, 0, nullptr);
                    sceneList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                    sceneList->SetGraphicsRootSignature(objRoot.Get());
                    sceneList->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                    D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                           {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                    D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                    sceneList->RSSetScissorRects(2, sc);
                    sceneList->RSSetViewports(2, v);
                    sceneList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{quadVb->GetGPUVirtualAddress(), sizeof(quad), 8},
                                                              {st.instances->GetGPUVirtualAddress(), 1024, 8}};
                    sceneList->IASetVertexBuffers(0, 2, vbvs);
                    const D3D12_INDEX_BUFFER_VIEW ibv{quadIb->GetGPUVirtualAddress(), sizeof(idx),
                                                      DXGI_FORMAT_R16_UINT};
                    sceneList->IASetIndexBuffer(&ibv);
                    for (UINT c = 0; c < 4; ++c)
                        sceneList->ExecuteIndirect(osig.Get(), 1, st.commands.Get(), c * 32, nullptr, 0);
                    sceneList->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                    for (UINT c = 4; c < 6; ++c)
                        sceneList->ExecuteIndirect(sig20.Get(), 1, st.commands20.Get(), c * 20, nullptr, 0);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    sceneList->ResourceBarrier(1, &b);
                    sceneList->Close();
                };
                auto chain_post = [&](ID3D12PipelineState* pso) {
                    postAlloc->Reset();
                    postList->Reset(postAlloc.Get(), nullptr);
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    postList->SetDescriptorHeaps(1, heaps);
                    postList->SetComputeRootSignature(bindRoot.Get());
                    postList->SetPipelineState(pso);
                    postList->SetComputeRootDescriptorTable(0, gpuAt(20));  // (spans both setups' views)
                    postList->SetComputeRoot32BitConstant(1, 40, 0);        // (heap 60: the image)
                    postList->Dispatch(1, 1, 1);
                    postList->Close();
                };
                uint64_t chainFrame = 0;
                auto chain_frame = [&](const ChainSet& st, const How& how) {
                    std::thread scene([&] { chain_scene(st); });  // (recorded first, on another thread)
                    scene.join();
                    chain_vis(st, how);
                    chain_post(how.post ? how.post : bindPso.Get());
                    ID3D12CommandList* lists[] = {r.list.Get(), sceneList.Get(), postList.Get()};
                    r.queue->ExecuteCommandLists(3, lists);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                    ++chainFrame;
                };
                struct Chain {
                    mv::FocusCullCounts c;
                    uint64_t fromOurs = 0, split = 0, left = 0, unaccounted = 0, violations = 0, pass = 0, check = 0,
                             fixed = 0, ring = 0, inlineRead = 0, eyes = 0, mismatch = 0;
                    int errors = 0;
                    std::string why;
                };
                // `n` frames (the two setups in turn), counted after `warm` frames.
                auto chain_run = [&](const mv::FocusCullTest& t, int warm, int n, const How& how, const char* what) {
                    mv::set_focus_cull(1, 1, t);
                    for (int i = 0; i < warm; ++i) chain_frame(sets2[chainFrame % 2], how);
                    const mv::FocusCullCounts a = mv::focus_cull_counts(true);
                    for (int i = 0; i < n; ++i) chain_frame(sets2[chainFrame % 2], how);
                    Chain out;
                    out.c = mv::focus_cull_counts(true);
                    out.errors = errors(what);
                    const mv::FocusCullCounts& b = out.c;
                    out.fromOurs = b.splitCulled - a.splitCulled;
                    out.split = b.splitIndirect - a.splitIndirect;
                    for (int i = 0; i < mv::kLefts; ++i)
                        if (b.left[i] > a.left[i]) {
                            out.left += b.left[i] - a.left[i];
                            out.why += " " + std::to_string(i) + ":" + std::to_string(b.left[i] - a.left[i]);
                        }
                    out.unaccounted = out.split - std::min(out.split, out.fromOurs + out.left);
                    out.violations = b.orderViolations - a.orderViolations;
                    out.pass = b.proofPass - a.proofPass;
                    out.check = b.proofCheck - a.proofCheck;
                    out.fixed = b.fixedViews - a.fixedViews;
                    out.ring = b.ringViews - a.ringViews;
                    out.inlineRead = b.reflectedInline - a.reflectedInline;
                    out.eyes = b.eyesFrustums - a.eyesFrustums;
                    out.mismatch = b.geometryMismatches - a.geometryMismatches;
                    if (out.why.empty()) out.why = " none";
                    return out;
                };
                auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
                mv::FocusCullTest traced = chainTest;
                traced.traceIn = 6;  // (a frame of the measured ones)
                const Chain whole = chain_run(traced, 4, 6, How{}, "focus cull: ACE's chain");
                const bool wholeOk = whole.split == 36 && whole.fromOurs == 36 && whole.left == 0 &&
                                     whole.unaccounted == 0 && whole.violations == 0 && whole.pass > 0 &&
                                     whole.check == 0 && whole.fixed > 0 && whole.ring == 0 && whole.mismatch == 0 &&
                                     whole.errors == 0 && !whole.c.off && whole.c.suspendedNow == 0;
                std::printf(
                    "d3d12 multiview gate FC8 ACE chain: split ExecuteIndirects=%llu from ours=%llu from the "
                    "game's=%llu (by why:%s) unaccounted=%llu violations=%llu identity proofs pass=%llu check=%llu "
                    "views fixed=%llu ring=%llu geometry_mismatch=%llu errors=%d -> %s\n",
                    u(whole.split), u(whole.fromOurs), u(whole.left), whole.why.c_str(), u(whole.unaccounted),
                    u(whole.violations), u(whole.pass), u(whole.check), u(whole.fixed), u(whole.ring),
                    u(whole.mismatch), whole.errors,
                    wholeOk ? "PASS" : "CHECK (a focus draw of ACE's chain not from ours, unaccounted, or wrong)");
                check(wholeOk,
                      "focus cull: ACE's whole chain (two setups in turn, ten cullings, a bindless post pass) feeds "
                      "every focus ExecuteIndirect from ours, none unaccounted, no violation, the proof whole");
                const std::string traceLine = log_last("focus cull: trace: list");
                bool traceOk = !traceLine.empty();
                for (const char* needle : {"barrier: setup", "copy: into setup", "culling dispatch: setup",
                                           "finalize: setup", "first focus ExecuteIndirect on setup"})
                    traceOk = traceOk && !log_last(needle).empty();
                std::printf("d3d12 multiview gate FC8 trace: one frame's lists in submission order %s -> %s\n",
                            traceOk ? "logged" : "missing", traceOk ? "PASS" : "CHECK (the trace's lines missing)");
                check(traceOk, "focus cull: the trace logs a frame's events on the followed buffers at submission");
                for (const char* needle :
                     {"focus cull trace: frame", "submitted 1 of 3 in submission", "culling dispatch: setup",
                      "finalize: setup", "first focus ExecuteIndirect on setup",
                      "its first whole finalize of ours submitted", "its first focus draw from ours submitted",
                      "fixed slots for our views"})
                    std::printf("     log: %s\n", log_last(needle).c_str());
                // Controls, each with the rule it checks taken away (the setups recover with whole frames after).
                mv::FocusCullTest allUavs = chainTest;
                allUavs.allUavs = true;
                const Chain noRule = chain_run(allUavs, 0, 6, How{}, "focus cull control: no reflection rule");
                std::printf(
                    "d3d12 multiview gate FC8 ACE chain control: every UAV of the bindless pass taken as a buffer "
                    "write, from ours=%llu of %llu (by why:%s) -> %s\n",
                    u(noRule.fromOurs), u(noRule.split), noRule.why.c_str(),
                    noRule.fromOurs < noRule.split ? "FAIL as it must" : "CHECK (no write seen)");
                check(noRule.fromOurs < noRule.split,
                      "focus cull control: without the reflection rule a bindless post pass stales ours");
                std::printf("     log: %s\n", log_last("writes setup").c_str());
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // A post pass whose reflection the worker hasn't read: read at its dispatch. Control: not read.
                How pending;
                pending.post = bind2Pso.Get();
                const Chain inl = chain_run(chainTest, 0, 6, pending, "focus cull: a pending reflection");
                const bool inlOk = inl.inlineRead == 1 && inl.fromOurs == inl.split && inl.split == 36 &&
                                   inl.violations == 0 && inl.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 pending reflection: read at the dispatch=%llu, from ours=%llu of %llu, "
                    "violations=%llu errors=%d -> %s\n",
                    u(inl.inlineRead), u(inl.fromOurs), u(inl.split), u(inl.violations), inl.errors,
                    inlOk ? "PASS" : "CHECK (a pending reflection staled ours, or wasn't read)");
                check(inlOk, "focus cull: a pass dispatched before the worker read it is judged by its reflection");
                std::printf("     log: %s\n", log_last("dispatched before the worker read its reflection").c_str());
                mv::FocusCullTest noInline = chainTest;
                noInline.noInlineReflection = true;
                How pending3;
                pending3.post = bind3Pso.Get();
                const Chain notRead = chain_run(noInline, 0, 6, pending3, "focus cull control: pending, not read");
                std::printf(
                    "d3d12 multiview gate FC8 pending reflection control: not read at the dispatch, from ours=%llu "
                    "of %llu -> %s\n",
                    u(notRead.fromOurs), u(notRead.split),
                    notRead.fromOurs < notRead.split ? "FAIL as it must" : "CHECK (an unknown pass left ours whole)");
                check(notRead.fromOurs < notRead.split,
                      "focus cull control: an unread pass is taken as writing anywhere");
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // No focus geometry yet: the dual cullings with the eyes' frustums, whole. Control: skipped.
                mv::FocusCullTest noGeo = chainTest;
                noGeo.noGeometry = true;
                const Chain eyes = chain_run(noGeo, 2, 6, How{}, "focus cull: no focus geometry");
                const bool eyesOk = eyes.eyes > 0 && eyes.fromOurs == eyes.split && eyes.split == 36 &&
                                    eyes.check == 0 && eyes.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 no geometry: dual cullings with the eyes' frustums=%llu, from ours=%llu "
                    "of %llu, proofs check=%llu errors=%d -> %s\n",
                    u(eyes.eyes), u(eyes.fromOurs), u(eyes.split), u(eyes.check), eyes.errors,
                    eyesOk ? "PASS" : "CHECK (no geometry left the culling not whole)");
                check(eyesOk, "focus cull: with no focus geometry the culling runs with the eyes' frustums, whole");
                std::printf("     log: %s\n", log_last("before any focus geometry").c_str());
                noGeo.noGeometryFallback = true;
                const Chain skipped = chain_run(noGeo, 0, 6, How{}, "focus cull control: no geometry, skipped");
                std::printf(
                    "d3d12 multiview gate FC8 no geometry control: skipped as before, from ours=%llu of %llu -> %s\n",
                    u(skipped.fromOurs), u(skipped.split),
                    skipped.fromOurs < skipped.split ? "FAIL as it must" : "CHECK (skipped cullings left it whole)");
                check(skipped.fromOurs < skipped.split, "focus cull control: skipping the culling isn't whole");
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // Fixed slots: control, a ring slot each dispatch.
                mv::FocusCullTest ringT = chainTest;
                ringT.ringSlots = true;
                const Chain ringRun = chain_run(ringT, 0, 2, How{}, "focus cull control: ring slots");
                const bool ringFails = ringRun.ring > 0 && ringRun.fixed == 0;
                std::printf(
                    "d3d12 multiview gate FC8 fixed slots control: ring slots each dispatch, ring=%llu fixed=%llu "
                    "-> %s\n",
                    u(ringRun.ring), u(ringRun.fixed), ringFails ? "FAIL as it must" : "CHECK (fixed slots used)");
                check(ringFails, "focus cull control: the ring path takes ring slots");
                // A UAV clear of the counts instead of their copy: not whole (ours can't follow it).
                How clearHow;
                clearHow.clearCounts = true;
                // (the scene recorded before the clear reads ours on the last whole finalize: caught at submission, a
                // violation that suspends the setup; the frames after read the game's)
                const bool unsuspended = mv::focus_cull_counts().suspendedNow == 0;
                const Chain cleared = chain_run(chainTest, 0, 4, clearHow, "focus cull: a UAV clear of the counts");
                const bool clearOk = unsuspended && cleared.fromOurs < cleared.split &&
                                     cleared.fromOurs + cleared.left == cleared.split && cleared.violations > 0 &&
                                     cleared.c.suspendedNow > 0 && cleared.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 UAV clear: counts cleared, not copied (none suspended before=%d): from "
                    "ours=%llu of %llu (by why:%s), violations caught at submission=%llu errors=%d -> %s\n",
                    unsuspended, u(cleared.fromOurs), u(cleared.split), cleared.why.c_str(), u(cleared.violations),
                    cleared.errors, clearOk ? "PASS" : "CHECK (a cleared culling read from ours unseen)");
                check(clearOk, "focus cull: a UAV clear of a followed buffer leaves ours not whole");
                std::printf("     log: %s\n", log_last("a UAV clear (").c_str());
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // An immediate write into the commands after our finalize: the same, caught.
                How immHow;
                immHow.immediate = true;
                const bool unsuspended2 = mv::focus_cull_counts().suspendedNow == 0;
                const Chain imm = chain_run(chainTest, 0, 4, immHow, "focus cull: an immediate write");
                const bool immOk = unsuspended2 && imm.fromOurs < imm.split && imm.fromOurs + imm.left == imm.split &&
                                   imm.violations > 0 && imm.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 immediate write: into the commands after the finalize: from ours=%llu "
                    "of %llu (by why:%s), violations caught at submission=%llu errors=%d -> %s\n",
                    u(imm.fromOurs), u(imm.split), imm.why.c_str(), u(imm.violations), imm.errors,
                    immOk ? "PASS" : "CHECK (an immediate write into ours unseen)");
                check(immOk, "focus cull: an immediate write into a followed buffer leaves ours not whole");
                std::printf("     log: %s\n", log_last("an immediate write (").c_str());
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // Guards that refuse a setup (each on fresh buffers: its own setup): an actor-culling-shaped
                // pipeline writing the counts, the culling dispatched indirectly, a Hi-Z culling with two frustums.
                UINT nextBase = 64;  // (past the image's view at 60 and the Hi-Z's at 61)
                auto refused_by = [&](const How& how, const char* what, const char* needle) {
                    const ChainSet fresh = chain_set(nextBase);
                    nextBase += 6;
                    mv::set_focus_cull(1, 1, chainTest);
                    chain_frame(fresh, How{});  // (its setup made by a plain frame)
                    const mv::FocusCullCounts a = mv::focus_cull_counts(true);
                    chain_frame(fresh, how);
                    const mv::FocusCullCounts b = mv::focus_cull_counts(true);
                    const int e = errors(what);
                    const uint64_t refusedN = b.setupsRefused - a.setupsRefused;
                    const bool ok = refusedN == 1 && e == 0 && !b.off;
                    std::printf("d3d12 multiview gate FC8 %s: setups not culled +%llu, errors=%d -> %s\n", what,
                                u(refusedN), e, ok ? "PASS" : "CHECK (the setup still culled)");
                    std::printf("     log: %s\n", log_last(needle).c_str());
                    return ok;
                };
                How actorHow;
                actorHow.actor = true;
                check(refused_by(actorHow, "actor culling", "culling chain's UAVs"),
                      "focus cull: an actor-culling-shaped pipeline writing a followed buffer refuses its setup");
                How indirectHow;
                indirectHow.indirect = true;
                check(refused_by(indirectHow, "indirect culling", "an indirect dispatch of the culling"),
                      "focus cull: an indirect dispatch of the culling refuses its setup");
                How hizHow;
                hizHow.hiZ = true;
                check(refused_by(hizHow, "Hi-Z dual culling", "a Hi-Z culling with two frustums"),
                      "focus cull: a Hi-Z culling with two frustums refuses its setup");
                {  // (control: plain frames of a fresh setup leave it culled)
                    const ChainSet fresh = chain_set(nextBase);
                    const mv::FocusCullCounts a = mv::focus_cull_counts(true);
                    chain_frame(fresh, How{});
                    chain_frame(fresh, How{});
                    const mv::FocusCullCounts b = mv::focus_cull_counts(true);
                    errors("focus cull: the guards' control");
                    std::printf(
                        "d3d12 multiview gate FC8 guards control: plain frames of a fresh setup, not culled +%llu -> "
                        "%s\n",
                        u(b.setupsRefused - a.setupsRefused),
                        b.setupsRefused == a.setupsRefused ? "FAIL as it must" : "CHECK (refused with no trigger)");
                    check(b.setupsRefused == a.setupsRefused, "focus cull control: no trigger, no refusal");
                }
                // The trace not armed: no new trace line (the last one as it was).
                chain_run(chainTest, 0, 2, How{}, "focus cull: trace off");
                const bool traceOff = log_last("focus cull: trace: list") == traceLine;
                std::printf("d3d12 multiview gate FC8 trace control: not armed, a new trace line=%d -> %s\n",
                            traceOff ? 0 : 1, traceOff ? "FAIL as it must" : "CHECK (traced unarmed)");
                check(traceOff, "focus cull control: the trace only when armed");
                std::printf("     log: %s\n", log_last("focus cull split on: last second").c_str());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1100));  // (the per-second line)
            mv::frame_from(g, 1.0, 0);
            const bool secondLine = !log_last("d3d12 multiview: focus cull on: last second").empty();
            check(secondLine, "focus cull: its per-second line is written");
            for (const char* needle : {"is an instance culling", "is the culling's finalize", "buffer made (",
                                       "the first dual-frustum", "focus cull proof identity", "focus cull proof focus",
                                       "not made again (", "d3d12 multiview: focus cull on"})
                std::printf("     log: %s\n", log_last(needle).c_str());
            mv::set_focus_cull(0, 0);
            mv::frame_from(g, 1.0, 0);
        }

        // The arguments written by another list (this one never moves them: COMMON, read by promotion), and a compute
        // root signature set twice with its root UAV bound between: the bindings D3D12 keeps are put back after our
        // copy pass, so the game's next Dispatch (no binding of its own) writes its marker where it bound it.
        constexpr char kMarkCs[] = R"(
RWByteAddressBuffer a : register(u0);
RWByteAddressBuffer b : register(u1);
[numthreads(1, 1, 1)] void main() { b.Store(0, 0x5157u); })";
        const auto mcs = dxil::compile_hlsl(kMarkCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        cpd.CS = {mcs.data(), mcs.size()};
        ComPtr<ID3D12PipelineState> markPso;
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&markPso));
        ComPtr<ID3D12Resource> scratch, marked, markBack;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&scratch));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&marked));
        D3D12_RESOURCE_DESC rbd = bd;
        rbd.Width = 256;
        const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
        r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&markBack));
        ComPtr<ID3D12Resource> args2, cnt2;  // (made in COMMON: the writer moves them, the drawing list never does)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&args2));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&cnt2));
        // The writer, its own list and submission: COMMON -> UAV, written, UAV -> COMMON.
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        {
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Transition = {args2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            b[1].Transition = {cnt2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(2, b);
            r.list->SetComputeRootSignature(csRoot.Get());
            r.list->SetComputeRootUnorderedAccessView(0, args2->GetGPUVirtualAddress());
            r.list->SetComputeRootUnorderedAccessView(1, cnt2->GetGPUVirtualAddress());
            r.list->Dispatch(1, 1, 1);
            for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(2, b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        const uint64_t i1 = mv::count(mv::kDoubledIndirect);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), ipso.Get());
        {
            r.list->SetComputeRootSignature(csRoot.Get());
            r.list->SetComputeRootUnorderedAccessView(0, scratch->GetGPUVirtualAddress());
            r.list->SetComputeRootUnorderedAccessView(1, marked->GetGPUVirtualAddress());
            r.list->SetComputeRootSignature(csRoot.Get());  // (the same again: the bindings stay)
            const float clear[4] = {-1, -1, -1, -1}, zero[4] = {};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            r.list->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            r.list->RSSetScissorRects(2, sc);
            r.list->RSSetViewports(2, v);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{vb->GetGPUVirtualAddress(), sizeof(verts), 8},
                                                      {ivb->GetGPUVirtualAddress(), sizeof(inst), 8}};
            r.list->IASetVertexBuffers(0, 2, vbvs);
            r.list->ExecuteIndirect(sig.Get(), 2, args2.Get(), 0, cnt2.Get(), 0);
            r.list->SetPipelineState(markPso.Get());
            r.list->Dispatch(1, 1, 1);  // (no binding of its own: the root UAVs set before the ExecuteIndirect)
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {marked.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            r.list->CopyBufferRegion(markBack.Get(), 0, marked.Get(), 0, 4);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        const Seen other = look();
        uint32_t mark = 0;
        {
            void* q = nullptr;
            markBack->Map(0, nullptr, &q);
            std::memcpy(&mark, q, 4);
            markBack->Unmap(0, nullptr);
        }
        const int otherErrors = errors("arguments from another list, compute root signature set twice");
        const bool otherOk = other.eyes == 0 && other.focus == 0 && other.depth0 == 0 && other.depth1 == 0 &&
                             mv::count(mv::kDoubledIndirect) == i1 + 1 && mark == 0x5157u && otherErrors == 0;
        std::printf(
            "d3d12 multiview gate F1 doubling other list: eyes=%d focus=%d depth=%d/%d doubled=%llu marker=0x%x "
            "errors=%d (arguments and count in COMMON, read by promotion; compute root signature set twice, its "
            "binding put back) -> %s\n",
            other.eyes, other.focus, other.depth0, other.depth1,
            static_cast<unsigned long long>(mv::count(mv::kDoubledIndirect) - i1), mark, otherErrors,
            otherOk ? "PASS" : "CHECK (see the FAIL lines)");
        check(otherOk,
              "doubling: arguments written by another list (COMMON) doubled with no barrier of ours on them; "
              "a compute binding kept across a repeated root signature is put back after our copy pass");

