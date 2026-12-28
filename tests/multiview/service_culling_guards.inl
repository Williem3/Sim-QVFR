// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus culling with focus textures, the memory guard, its controls, replaced and refused buffers, enhanced
// barriers, the command guard and two interleaved setups.
            {  // Focus textures (a size past the eye) with focus culling: split lists (mode 2) and the focus
                // ExecuteIndirects from our culled commands (mode 1) into the textures, against the same frame drawn
                // with culling off (every stereo draw split by the textures' own route) at that size.
                mv::set_focus_textures(true);
                mv::focus_textures_settle_ms(0);
                picDensity = 3.0;
                auto tex = [&]() {
                    std::vector<float> f;
                    if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(colour.Get())) {
                        UINT w = 0, h = 0;
                        const std::vector<uint8_t> b = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                        f.resize(b.size() / 4);
                        std::memcpy(f.data(), b.data(), b.size());
                    }
                    return f;
                };
                picture(0, 0, plain, "focus textures, cull: warm-up");
                const Picture refPic = picture(0, 0, plain, "focus textures, cull: off");
                const std::vector<float> ref = tex();
                const mv::FocusCullCounts f0 = mv::focus_cull_counts();
                const Picture splitPic = picture(2, 0, plain, "focus textures, cull: split");
                const std::vector<float> splitTex = tex();
                const mv::FocusCullCounts f1 = mv::focus_cull_counts();
                const Picture culledPic = picture(1, 2, plain, "focus textures, cull: culled");
                const std::vector<float> culledTex = tex();
                const mv::FocusCullCounts f2 = mv::focus_cull_counts(true);
                const Picture lostPic = picture(1, 2, narrowTest, "focus textures, cull: margin 0.5 (control)");
                const std::vector<float> lostTex = tex();
                uint32_t fw = 0, fh = 0;
                mv::focus_textures_size(fw, fh);
                const int sDiff = differ(ref, splitTex), cDiff = differ(ref, culledTex), lDiff = differ(ref, lostTex);
                const int e0 = differ(doubledRoute.s0, refPic.s0) + differ(doubledRoute.s0, splitPic.s0) +
                               differ(doubledRoute.s0, culledPic.s0);
                const int errs = refPic.errors + splitPic.errors + culledPic.errors + lostPic.errors;
                const uint64_t splitN = f1.splitIndirect - f0.splitIndirect, culledN = f2.splitCulled - f1.splitCulled;
                const bool ftOk = fw == 96 && !ref.empty() && drawn(ref) > 0 && sDiff == 0 && cDiff == 0 && e0 == 0 &&
                                  splitN == 8 && culledN == 8 && errs == 0;
                std::printf(
                    "d3d12 multiview gate focus-textures cull: size=%ux%u drawn=%d px; split differs %d, culled "
                    "differs %d from culling off; eyes differ %d; split ExecuteIndirects=%llu culled=%llu errors=%d -> %s\n",
                    fw, fh, drawn(ref), sDiff, cDiff, e0, static_cast<unsigned long long>(splitN),
                    static_cast<unsigned long long>(culledN), errs, ftOk ? "PASS" : "CHECK (see the numbers)");
                std::printf(
                    "d3d12 multiview gate focus-textures cull control: margin 0.5, the texture differs %d -> %s\n",
                    lDiff, lDiff > 0 ? "FAIL as it must" : "CHECK (the straddler survived half a box)");
                check(ftOk && lDiff > 0,
                      "focus textures with focus culling: split lists and culled ExecuteIndirects draw the focus "
                      "textures as culling off does, the eyes as the doubled route");
                // Focus groups over these ExecuteIndirects (a root SRV set by each command, set again by the game
                // after them): split lists (mode 2) and our culled commands (mode 1), the eyes by the game's pipeline
                // and by the flag twin, grouped against per draw; each grouped picture's ExecuteIndirects in groups.
                {
                    struct Case {
                        const char* name;
                        uint32_t mode, proof;
                        bool twinEyes;
                    };
                    const Case cases[] = {{"split", 2, 0, false},
                                          {"culled", 1, 2, false},
                                          {"split, eyes by the flag twin", 2, 0, true},
                                          {"culled, eyes by the flag twin", 1, 2, true}};
                    const float mipWas = mv::periphery_mip_counts().levels;
                    const bool mipOnWas = mv::periphery_mip_counts().on;
                    int casesFailed = 0;
                    for (const Case& c : cases) {
                        mv::set_periphery_mip_twins(c.twinEyes || mipOnWas);
                        mv::set_periphery_mip(c.twinEyes ? 1.0f : mipWas);
                        mv::set_focus_group(false);
                        const Picture perPic = picture(c.mode, c.proof, plain, "focus groups over culling: per draw");
                        const std::vector<float> perTex = tex();
                        const mv::FocusGroupCounts g0 = mv::focus_group_counts();
                        const mv::FocusCullCounts k0 = mv::focus_cull_counts();
                        const uint64_t eyes0 = mv::periphery_mip_counts().eyeDraws;
                        mv::set_focus_group(true);
                        const Picture grpPic = picture(c.mode, c.proof, plain, "focus groups over culling: grouped");
                        const std::vector<float> grpTex = tex();
                        const mv::FocusGroupCounts g1 = mv::focus_group_counts();
                        const mv::FocusCullCounts k1 = mv::focus_cull_counts(true);
                        const uint64_t eyesN = mv::periphery_mip_counts().eyeDraws - eyes0;
                        const int texD = differ(perTex, grpTex), s0D = differ(perPic.s0, grpPic.s0);
                        const uint64_t keptEi = (g1.kept[6] - g0.kept[6]) + (g1.kept[7] - g0.kept[7]),
                                       grpDraws = g1.draws - g0.draws, culledCnt = k1.splitCulled - k0.splitCulled;
                        // (two frames, each 4 ExecuteIndirects and a direct stereo draw: 10 focus draws grouped)
                        const bool caseOk = !perTex.empty() && drawn(grpTex) > 0 && texD == 0 && s0D == 0 &&
                                            keptEi == 0 && grpDraws == 10 && (c.mode != 1 || culledCnt == 8) &&
                                            (!c.twinEyes || eyesN == 10) && perPic.errors == 0 && grpPic.errors == 0;
                        casesFailed += caseOk ? 0 : 1;
                        std::printf(
                            "d3d12 multiview gate focus-group culling %s: texture differs %d, slice 0 differs %d; "
                            "grouped draws=%llu kept_indirect=%llu culled=%llu eyes_by_twin=%llu errors=%d/%d -> %s\n",
                            c.name, texD, s0D, static_cast<unsigned long long>(grpDraws),
                            static_cast<unsigned long long>(keptEi), static_cast<unsigned long long>(culledCnt),
                            static_cast<unsigned long long>(eyesN), perPic.errors, grpPic.errors,
                            caseOk ? "PASS" : "CHECK (see the numbers)");
                    }
                    mv::set_periphery_mip_twins(mipOnWas);
                    mv::set_periphery_mip(mipWas);
                    // Control (the reset not followed is the mix's: here it would read a null root SRV): the group
                    // not drawn at the instances' barrier back, so its focus draws read them after it.
                    mv::focus_group_test(1u << 1);
                    const Picture late = picture(2, 0, plain, "focus groups over culling: control");
                    mv::focus_group_test(0);
                    std::printf(
                        "d3d12 multiview gate focus-group culling control: the barrier reason left out, debug "
                        "errors=%d -> %s\n",
                        late.errors, late.errors > 0 ? "FAIL as it must" : "CHECK (the debug layer saw nothing)");
                    picture(2, 0, plain, "focus groups over culling: after the control");
                    check(casesFailed == 0,
                          "focus groups over focus culling: ExecuteIndirects setting a root SRV, split and from our "
                          "culled commands, the eyes by the game's pipeline and by the flag twin, grouped exactly as "
                          "per draw");
                }
                picDensity = 1.0;
                mv::set_focus_textures(false);
                mv::focus_textures_settle_ms(500);
                picture(1, 2, plain, "focus textures, cull: off again");
            }
            for (const char* needle : {"focus-flag twin", "the first focus ExecuteIndirect drawn from our culled",
                                       "focus cull split on: last second"})
                std::printf("     log: %s\n", log_last(needle).c_str());
            // The memory guard over the OS's budget sheds focus culling's buffers: culling off, the focus views drawn
            // from the game's commands (both slices as the doubled route), none of ours left; restored, culled again.
            // Buffers made with the guard off (never counted) let go by a later shed leave the count at 0, not
            // wrapped (the log's 17592186044218 MB). Control: a shed with nothing of ours lets go 0 bytes.
            {
                constexpr uint64_t kMB = 1ull << 20;
                mv::set_focus_cull(1, 2, plain);
                auto runFor = [&](double seconds) {
                    const auto until =
                        std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
                    while (std::chrono::steady_clock::now() < until) {
                        visibility(false);
                        draws();
                        mv::frame_from(g, 1.0, 0);
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                };
                mv::vram_guard_reset();
                mv::vram_restore_ms(300);
                mv::set_vram_guard(95);
                const uint64_t before = mv::focus_cull_counts().oursBytes;
                mv::vram_test(10100 * kMB, 10000 * kMB);
                runFor(0.8);
                const mv::FocusCullCounts s1 = mv::focus_cull_counts();
                const Picture shedPic = picture(1, 2, plain, "vram shed: culling off");
                const int vd0 = differ(doubledRoute.s0, shedPic.s0), vd1 = differ(doubledRoute.s1, shedPic.s1);
                mv::set_vram_guard(0);  // (restored with the guard off: its buffers made uncounted)
                mv::vram_test(9000 * kMB, 10000 * kMB);
                runFor(0.6);
                const mv::FocusCullCounts r0 = mv::focus_cull_counts();
                const Picture back = picture(1, 2, plain, "vram restored: culled again");
                const mv::FocusCullCounts r1 = mv::focus_cull_counts(true);
                mv::set_vram_guard(95);  // a second shed lets go what was never counted
                mv::vram_test(10100 * kMB, 10000 * kMB);
                runFor(0.8);
                const mv::FocusCullCounts s2 = mv::focus_cull_counts();
                const uint64_t emptyShed = s2.oursBytes;  // (the control: nothing of ours made while shedding)
                mv::vram_test(9000 * kMB, 10000 * kMB);
                runFor(0.6);
                mv::vram_test(0, 0);
                mv::set_vram_guard(85);
                mv::vram_restore_ms(0);
                mv::vram_guard_reset();
                const bool shedOk = before > 0 && s1.shed && s1.oursBytes == 0 && vd0 == 0 && vd1 == 0 &&
                                    shedPic.errors == 0 && !r1.shed && r1.splitCulled > r0.splitCulled &&
                                    back.errors == 0 && s2.shed && s2.vramCull == 0;
                std::printf(
                    "d3d12 multiview gate vram shed culling: ours %llu MB -> %llu MB shed=%d; slice 0 differs %d, "
                    "slice 1 differs %d from the doubled route; restored: culled again %llu; a second shed of "
                    "buffers made uncounted: the guard's count %llu MB -> %s\n",
                    static_cast<unsigned long long>(before >> 20), static_cast<unsigned long long>(s1.oursBytes >> 20),
                    s1.shed ? 1 : 0, vd0, vd1, static_cast<unsigned long long>(r1.splitCulled - r0.splitCulled),
                    static_cast<unsigned long long>(s2.vramCull >> 20), shedOk ? "PASS" : "CHECK (see the counts)");
                std::printf("     log: %s\n", log_last("focus cull: setup").c_str());
                std::printf(
                    "d3d12 multiview gate vram shed culling control: shedding, nothing of ours to let go: %llu B -> "
                    "%s\n",
                    static_cast<unsigned long long>(emptyShed), emptyShed == 0 ? "FAIL as it must" : "CHECK");
                check(shedOk && emptyShed == 0,
                      "vram guard: over the budget focus culling's buffers are let go (the focus views from the game's "
                      "commands, both slices right), made again once restored; the count never wraps");
                run(2, plain, 2, "vram shed: the setups learnt again");  // (the gates below begin from learnt ones)
            }

            // Controls, each must fail its check.
            const Seen narrow = run(2, {-1, false, 0, 0.5f, true}, 2, "focus cull control: margin 0.5");
            const bool narrowFails = at(narrow.c.ourCounts, 1) == 0 && at(narrow.c.gameCounts, 1) == 2;
            std::printf("d3d12 multiview gate FC1 control margin 0.5: straddling %u (game %u) -> %s\n",
                        at(narrow.c.ourCounts, 1), at(narrow.c.gameCounts, 1),
                        narrowFails ? "FAIL as it must" : "CHECK (the straddler survived half a box)");
            check(narrowFails, "focus cull control: a margin of 0.5 loses the straddling object");
            run(1, plain, 1, "focus cull: back to proof 1");
            const Seen noCopy = run(1, {-1, true, 0, 0, true}, 2, "focus cull control: template copy skipped");
            const bool noCopyFails = noCopy.c.equal < noCopy.c.commands && noCopy.errors == 0;
            std::printf("d3d12 multiview gate FC1 control template copy skipped: equal=%u of %u -> %s\n",
                        noCopy.c.equal, noCopy.c.commands,
                        noCopyFails ? "FAIL as it must" : "CHECK (the commands matched without their template)");
            check(noCopyFails, "focus cull control: without the template copy our commands differ");
            const Seen few = run(1, {-1, false, 52, 0, true}, 2, "focus cull control: 52 of 54 constants");
            const bool fewFails = few.c.equal < few.c.commands && at(few.c.ourCounts, 3) == 0;
            std::printf("d3d12 multiview gate FC1 control 52 of 54 constants: equal=%u of %u, car proximity %u -> %s\n",
                        few.c.equal, few.c.commands, at(few.c.ourCounts, 3),
                        fewFails ? "FAIL as it must" : "CHECK (the last two constants made no difference)");
            check(fewFails, "focus cull control: only 52 of the 54 constants changes the commands");
            run(1, plain, 1, "focus cull: back to proof 1");
            errors("focus cull: before the barrier control");
            const Seen gap = run(1, {1, false, 0, 0, true}, 1, "focus cull control: a mirrored barrier left out");
            std::printf("d3d12 multiview gate FC1 control a mirrored barrier left out: debug errors=%d -> %s\n",
                        gap.errors, gap.errors > 0 ? "FAIL as it must" : "CHECK (the debug layer saw nothing)");
            check(gap.errors > 0, "focus cull control: one mirrored barrier left out is a debug layer error");
            // A followed buffer let go by the game and replaced by a bigger one (a track load): ours holds the old one
            // (its address can't come back as another buffer while we compare against it), a copy into the new one
            // before its culling isn't made into ours, and the next frames follow the new one, the proof whole again.
            {
                run(1, plain, 1, "focus cull: before the replacement");
                ID3D12Resource* oldRaw = countsBuf.Get();
                oldRaw->AddRef();
                const ULONG refs = oldRaw->Release();  // (the test's and ours)
                countsBuf = buffer(def, 4096, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(countsBuf.Get(), nullptr, &uv, cpuAt(2));
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                r.device->CreateShaderResourceView(countsBuf.Get(), &sv, cpuAt(4));
                const uint64_t copies0 = mv::focus_cull_counts().copies;
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {countsBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
                r.list->ResourceBarrier(1, &b);
                r.list->CopyBufferRegion(countsBuf.Get(), 1024, templates.Get(), 0, 256);  // (past the old 256 B)
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                const uint64_t copiesBig = mv::focus_cull_counts().copies - copies0;
                const int bigErrors = errors("focus cull: a copy into the replacement");
                const mv::FocusCullCounts before = mv::focus_cull_counts();
                const Seen again = run(1, plain, 3, "focus cull: the replacement followed");
                const bool replaced = refs >= 2 && copiesBig == 0 && bigErrors == 0 && again.errors == 0 &&
                                      again.c.refollows > before.refollows && again.c.proofPass > before.proofPass &&
                                      again.c.equal == again.c.commands && again.c.commands == 8 && !again.c.off;
                std::printf(
                    "d3d12 multiview gate FC4 replaced buffer: held refs=%lu, copy into the new one made into "
                    "ours=%llu "
                    "errors=%d; followed again (refollows %llu), identity equal=%u of %u, errors=%d -> %s\n",
                    refs, static_cast<unsigned long long>(copiesBig), bigErrors,
                    static_cast<unsigned long long>(again.c.refollows), again.c.equal, again.c.commands, again.errors,
                    replaced ? "PASS" : "CHECK (the old buffer not held, a copy made, or the new one not followed)");
                check(
                    replaced,
                    "focus cull: a followed buffer the game replaces is held until followed again; nothing of the new "
                    "one is copied into ours before");
            }
            // A culling shader with a UAV beyond its three: refused (our dispatch would write the game's buffer).
            {
                std::string extra = kCullCs;
                extra.replace(
                    extra.find("RWStructuredBuffer<uint> stats : register(u2);"),
                    std::strlen("RWStructuredBuffer<uint> stats : register(u2);"),
                    "RWStructuredBuffer<uint> stats : register(u2);\nRWByteAddressBuffer debugOut : register(u3);");
                extra.replace(extra.find("    InterlockedAdd(stats[statsSlot], 1);"),
                              std::strlen("    InterlockedAdd(stats[statsSlot], 1);"),
                              "    InterlockedAdd(stats[statsSlot], 1);\n    debugOut.Store(i * 4, 1);");
                const auto ecs = dxil::compile_hlsl(extra, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const mv::cull::CullShape es = mv::cull::cull_shape(dxil::disassemble(ecs.data(), ecs.size()));
                const bool refused = !ecs.empty() && !es.found && es.why.find("debugOut") != std::string::npos;
                std::printf("d3d12 multiview gate FC4 extra UAV: found=%d why=\"%s\" -> %s\n", es.found, es.why.c_str(),
                            refused ? "PASS" : "CHECK (a culling with another UAV taken)");
                check(refused, "focus cull: a culling shader with a UAV beyond its three is refused");
            }
            // An enhanced barrier on a followed buffer: focus culling off (ours can't follow it). Control: the legacy
            // barriers of a frame leave it on.
            {
                D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
                ComPtr<ID3D12GraphicsCommandList7> l7;
                const bool enhanced =
                    SUCCEEDED(r.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))) &&
                    o12.EnhancedBarriersSupported && SUCCEEDED(r.list.As(&l7));
                const Seen legacy = run(1, plain, 1, "focus cull: legacy barriers");
                if (!enhanced) {
                    std::printf("d3d12 multiview gate FC4 enhanced barrier: not supported on this device -> SKIP\n");
                } else {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    D3D12_BUFFER_BARRIER bb{D3D12_BARRIER_SYNC_NONE,
                                            D3D12_BARRIER_SYNC_NONE,
                                            D3D12_BARRIER_ACCESS_NO_ACCESS,
                                            D3D12_BARRIER_ACCESS_NO_ACCESS,
                                            countsBuf.Get(),
                                            0,
                                            UINT64_MAX};
                    D3D12_BARRIER_GROUP group{};
                    group.Type = D3D12_BARRIER_TYPE_BUFFER;
                    group.NumBarriers = 1;
                    group.pBufferBarriers = &bb;
                    l7->Barrier(1, &group);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    errors("focus cull: an enhanced barrier");
                    const bool off = mv::focus_cull_counts().off;
                    std::printf("d3d12 multiview gate FC4 enhanced barrier: off=%d -> %s\n", off,
                                off ? "PASS" : "CHECK (ours left to follow a barrier it can't)");
                    check(off, "focus cull: an enhanced barrier on a followed buffer turns it off");
                }
                std::printf("d3d12 multiview gate FC4 enhanced barrier control: legacy barriers only, off=%d -> %s\n",
                            legacy.c.off, !legacy.c.off ? "FAIL as it must" : "CHECK (off without one)");
                check(!legacy.c.off, "focus cull control: legacy barriers leave it on");
            }
            // The guard on our culled commands: our first command's instanceCount written past the visible
            // instances' capacity (1024 B: 256 instances) after our finalize, as a stale or foreign buffer would hold
            // it. Every instanceCount of ours zeroed on the GPU, counted, the setup refused (its focus draws from the
            // game's commands). Control: the guard with no bound, ours keep the value. Then the setup let go (idle),
            // so the gates after start from a fresh one.
            {
                constexpr uint32_t kPoison = 0x40000000u;
                mv::FocusCullTest poisoned = plain;
                poisoned.guardPoison = kPoison;
                mv::FocusCullTest unbounded = poisoned;
                unbounded.noGuard = true;
                const Seen ctl = run(2, unbounded, 2, "focus cull: the guard's control");
                const bool ctlKept = !ctl.c.ourCounts.empty() && ctl.c.ourCounts[0] == kPoison;
                const Seen guarded = run(2, poisoned, 2, "focus cull: the guard");
                const bool zeroed =
                    !guarded.c.ourCounts.empty() &&
                    std::all_of(guarded.c.ourCounts.begin(), guarded.c.ourCounts.end(), [](uint32_t n) { return !n; });
                const bool guardOk = guarded.c.guardRuns > ctl.c.guardRuns && guarded.c.guardTrips > ctl.c.guardTrips &&
                                     guarded.c.guardRefused > ctl.c.guardRefused && zeroed && guarded.errors == 0 &&
                                     ctl.errors == 0 && !guarded.c.off;
                std::printf(
                    "d3d12 multiview gate FC9 guard: instanceCount 0x%x past 256 instances: runs=%llu trips=%llu "
                    "refused=%llu ours zeroed=%d (sum %llu, game %llu) errors=%d -> %s\n",
                    kPoison, static_cast<unsigned long long>(guarded.c.guardRuns - ctl.c.guardRuns),
                    static_cast<unsigned long long>(guarded.c.guardTrips - ctl.c.guardTrips),
                    static_cast<unsigned long long>(guarded.c.guardRefused - ctl.c.guardRefused), zeroed ? 1 : 0,
                    static_cast<unsigned long long>(guarded.c.ourInstances),
                    static_cast<unsigned long long>(guarded.c.gameInstances), guarded.errors,
                    guardOk ? "PASS" : "CHECK (not zeroed, not counted or the setup not refused)");
                std::printf("d3d12 multiview gate FC9 guard control: no bound, ours[0]=0x%x (sum %llu) -> %s\n",
                            ctl.c.ourCounts.empty() ? 0u : ctl.c.ourCounts[0],
                            static_cast<unsigned long long>(ctl.c.ourInstances),
                            ctlKept ? "FAIL as it must" : "CHECK (the value didn't reach ours: the gate can't tell)");
                check(guardOk,
                      "focus cull: an instanceCount of ours past the visible instances' capacity zeroes our commands "
                      "and refuses the setup");
                check(ctlKept, "focus cull control: with no bound the guard leaves the value in our commands");
                mv::FocusCullTest idle = plain;
                idle.idleFrames = 2;
                mv::set_focus_cull(1, 1, idle);
                for (int f = 0; f < 6; ++f) mv::frame_from(g, 1.0, 0);
                const mv::FocusCullCounts after = mv::focus_cull_counts(true);
                std::printf("d3d12 multiview gate FC9 guard: the refused setup let go after idle frames, setups=%llu\n",
                            static_cast<unsigned long long>(after.setups));
                check(after.setups == 0, "focus cull: the guard's refused setup let go for the gates after");
            }
            // Two culling setups in one frame, interleaved (ACE: two buffer sets, frames in flight, and more views): a
            // second set of visible instances, counts and commands, its culling and finalize between the first's. Each
            // is followed as its own setup with its own buffers of ours, neither replaces the other, both proofs pass.
            // Then the second unused for a few frames is let go; made again past the bytes cap it isn't culled (said),
            // the first still is, and focus culling stays on.
            {
                ComPtr<ID3D12Resource> instancesB =
                                           buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true),
                                       countsB = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true),
                                       commandsB = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.NumElements = 1024 / 4;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    r.device->CreateUnorderedAccessView(instancesB.Get(), nullptr, &uv, cpuAt(9));
                    uv.Format = DXGI_FORMAT_UNKNOWN;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(countsB.Get(), nullptr, &uv, cpuAt(10));
                    uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(commandsB.Get(), nullptr, &uv, cpuAt(14));
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(countsB.Get(), &sv, cpuAt(12));
                }
                struct Set {
                    ID3D12Resource *instances, *counts, *commands;
                    UINT inst, cnt, cntSrv, cmd;
                };
                const Set sets[2] = {{instances.Get(), countsBuf.Get(), commands.Get(), 1, 2, 4, 6},
                                     {instancesB.Get(), countsB.Get(), commandsB.Get(), 9, 10, 12, 14}};
                auto both = [&](bool withB) {
                    fill_templates();
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                        r.list->ResourceBarrier(1, &b);
                    };
                    const UINT n = withB ? 2 : 1;
                    for (UINT k = 0; k < n; ++k) {
                        const Set& st = sets[k];
                        move(st.counts, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(st.counts, 0, templates.Get(), 0, 32);
                        move(st.counts, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        move(st.commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(st.commands, 0, templates.Get(), 256, 256);
                        move(st.commands, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        move(st.instances, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    r.list->SetDescriptorHeaps(1, heaps);
                    r.list->SetComputeRootSignature(cullRoot.Get());
                    r.list->SetPipelineState(cullPso.Get());
                    uint32_t k54[54] = {};
                    const float one = 1.0f;
                    for (int i = 0; i < 4; ++i) {
                        std::memcpy(&k54[5 * i], &one, 4);
                        std::memcpy(&k54[28 + 5 * i], &one, 4);
                    }
                    k54[23] = 1, k54[49] = 1, k54[52] = 1;
                    for (UINT k = 0; k < n; ++k) {  // (the cullings one after the other: A's, then B's)
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(0));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(sets[k].inst));
                        r.list->SetComputeRootDescriptorTable(3, gpuAt(sets[k].cnt));
                        r.list->SetComputeRootDescriptorTable(4, gpuAt(3));
                        r.list->SetComputeRoot32BitConstants(0, 54, k54, 0);
                        r.list->Dispatch(1, 1, 1);
                    }
                    for (UINT k = 0; k < n; ++k) {
                        D3D12_RESOURCE_BARRIER ub{};
                        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        ub.UAV.pResource = sets[k].counts;
                        r.list->ResourceBarrier(1, &ub);
                        move(sets[k].counts, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }
                    r.list->SetComputeRootSignature(finRoot.Get());
                    r.list->SetPipelineState(finPso.Get());
                    for (UINT k = 0; k < n; ++k) {  // (the finalizes, B's first: interleaved)
                        const Set& st = sets[n - 1 - k];
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(0));
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(st.cntSrv));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(5));
                        r.list->SetComputeRootDescriptorTable(3, gpuAt(st.cmd));
                        r.list->Dispatch(1, 1, 1);
                    }
                    for (UINT k = 0; k < n; ++k) {
                        const Set& st = sets[k];
                        move(st.commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                        move(st.instances, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        move(st.counts, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                };
                auto frames_of = [&](bool withB, int nFrames, const mv::FocusCullTest& t, const char* what) {
                    mv::set_focus_cull(1, 1, t);
                    for (int i = 0; i < nFrames; ++i) both(withB);
                    return Seen{mv::focus_cull_counts(true), errors(what)};
                };
                const mv::FocusCullCounts s0 = mv::focus_cull_counts(true);
                const Seen two = frames_of(true, 4, plain, "focus cull: two setups in one frame");
                const bool twoOk = two.c.setups == 2 && two.c.proofPass >= s0.proofPass + 4 &&
                                   two.c.proofCheck == s0.proofCheck && two.c.refollows == s0.refollows &&
                                   two.errors == 0 && !two.c.off && two.c.setupsRefused == s0.setupsRefused;
                std::printf(
                    "d3d12 multiview gate FC5 two setups: followed=%llu not_culled=%llu proofs pass=%llu check=%llu "
                    "refollows=%llu errors=%d off=%d -> %s\n",
                    static_cast<unsigned long long>(two.c.setups),
                    static_cast<unsigned long long>(two.c.setupsRefused - s0.setupsRefused),
                    static_cast<unsigned long long>(two.c.proofPass - s0.proofPass),
                    static_cast<unsigned long long>(two.c.proofCheck - s0.proofCheck),
                    static_cast<unsigned long long>(two.c.refollows - s0.refollows), two.errors, two.c.off,
                    twoOk ? "PASS" : "CHECK (a setup replaced the other, a proof failed, or it went off)");
                check(twoOk,
                      "focus cull: two culling setups in one frame are each followed with buffers of their own, both "
                      "proofs equal, nothing replaced");
                mv::FocusCullTest idle = plain;
                idle.idleFrames = 3;
                const Seen alone = frames_of(false, 6, idle, "focus cull: the second setup unused");
                const bool letGo = alone.c.setups == 1 && alone.c.setupsLetGo > two.c.setupsLetGo && alone.errors == 0;
                std::printf("d3d12 multiview gate FC5 idle: setups=%llu let go=%llu errors=%d -> %s\n",
                            static_cast<unsigned long long>(alone.c.setups),
                            static_cast<unsigned long long>(alone.c.setupsLetGo - two.c.setupsLetGo), alone.errors,
                            letGo ? "PASS" : "CHECK (an unused setup kept)");
                check(letGo, "focus cull: a setup unused for its frames is let go");
                mv::FocusCullTest capped = plain;
                capped.mostBytes = 2048;  // (the first's buffers of ours fit; a second set's visible instances don't)
                const Seen cap = frames_of(true, 3, capped, "focus cull: the second setup past the cap");
                const bool capOk = cap.c.setups == 2 && cap.c.setupsRefused == alone.c.setupsRefused + 1 &&
                                   cap.c.proofPass > alone.c.proofPass && cap.c.proofCheck == alone.c.proofCheck &&
                                   !cap.c.off && cap.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC5 cap: setups=%llu not culled=%llu first's proofs pass=%llu check=%llu "
                    "off=%d errors=%d -> %s\n",
                    static_cast<unsigned long long>(cap.c.setups),
                    static_cast<unsigned long long>(cap.c.setupsRefused - alone.c.setupsRefused),
                    static_cast<unsigned long long>(cap.c.proofPass - alone.c.proofPass),
                    static_cast<unsigned long long>(cap.c.proofCheck - alone.c.proofCheck), cap.c.off, cap.errors,
                    capOk ? "PASS" : "CHECK (past the cap: off, or the first not culled)");
                check(capOk, "focus cull: a setup past the bytes cap isn't culled; the others are, and it stays on");
                std::printf(
                    "d3d12 multiview gate FC5 cap control: the same frames under no cap, not culled=%llu -> %s\n",
                    static_cast<unsigned long long>(two.c.setupsRefused - s0.setupsRefused),
                    two.c.setupsRefused == s0.setupsRefused ? "FAIL as it must" : "CHECK (refused without a cap)");
                check(two.c.setupsRefused == s0.setupsRefused, "focus cull control: without the cap both are culled");
                for (const char* needle : {"focus cull: setup 2:", "NOT culled (our", "let go ("})
                    std::printf("     log: %s\n", log_last(needle).c_str());
            }
