// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus groups past vertex buffer slot 15, the keep reasons, two recording threads, refused flush hooks and
// one gate per reason a group is drawn.
                // Vertex buffer slots past 15 (D3D12 has 32): a set there draws the group first.
                {
                    auto highMix = [&](ID3D12GraphicsCommandList* l) {
                        begin(l, psoHigh.Get());
                        l->IASetVertexBuffers(20, 1, &offVa);
                        consts(l, 0.0f, 0.0f, 0.3f, 0.6f);
                        l->DrawInstanced(4, 2, 0, 0);
                        l->IASetVertexBuffers(20, 1, &offVb);
                        consts(l, 0.05f, 0.0f, 0.8f, 0.2f);
                        l->DrawInstanced(4, 2, 0, 0);
                        end(l, true);
                    };
                    const Shot hPer = run(false, highMix);
                    const mv::FocusGroupCounts h0 = mv::focus_group_counts();
                    const Shot hGrp = run(true, highMix);
                    const mv::FocusGroupCounts h1 = mv::focus_group_counts();
                    mv::focus_group_test(1u << 15);
                    const Shot hCtl = run(true, highMix);
                    mv::focus_group_test(0);
                    const int hErr = errors("focus groups: vertex buffer slot 20");
                    const int hd = diff(hPer.focus, hGrp.focus) + diff(hPer.eyes, hGrp.eyes),
                              hc = diff(hPer.focus, hCtl.focus);
                    const uint64_t hAt = h1.flushes[15] - h0.flushes[15];
                    const bool hOk = psoHigh && hd == 0 && hAt >= 1 && !hErr;
                    std::printf(
                        "d3d12 multiview gate focus-group vertex buffer slot 20: drawn_at_it=%llu diff=%d errors=%d -> "
                        "%s\n",
                        static_cast<unsigned long long>(hAt), hd, hErr, hOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf(
                        "d3d12 multiview gate focus-group vertex buffer slot 20 control: not drawn at it, "
                        "focus_diff=%d -> %s\n",
                        hc, hc > 0 ? "FAIL as it must" : "CHECK (it matched)");
                    check(hOk && hc > 0, "focus groups: a vertex buffer set at slot 16 or past draws the group first");
                }
                // Keep reasons: a bundle and ClearState earlier in the list keep the stereo draws after it per draw.
                {
                    auto afterBreak = [&](int how) {
                        return [&, how](ID3D12GraphicsCommandList* l) {
                            begin(l, psoColour.Get());
                            consts(l, 0.0f, 0.0f, 0.3f, 0.6f);
                            l->DrawInstanced(4, 2, 0, 0);
                            if (how == 1) l->ExecuteBundle(bundle.Get());
                            if (how == 2) {
                                l->ClearState(psoColour.Get());  // (everything set again after it)
                                l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                                ID3D12DescriptorHeap* heaps[] = {srvHeap.Get()};
                                l->SetDescriptorHeaps(1, heaps);
                                l->SetGraphicsRootSignature(root.Get());
                                l->RSSetScissorRects(2, gs);
                                l->RSSetViewports(2, gv);
                                l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                                l->IASetVertexBuffers(0, 1, &vbv);
                            }
                            for (int k = 0; k < 4; ++k) {
                                consts(l, 0.03f * k, 0.02f * k, 0.2f * k, 0.4f);
                                l->DrawInstanced(4, 2, 0, 0);
                            }
                            end(l, true);
                        };
                    };
                    int keepFailed = 0;
                    uint64_t ctlKeptB = 0;
                    for (int how = 0; how < 3; ++how) {
                        const Shot kPer = run(false, afterBreak(how));
                        const mv::FocusGroupCounts k0 = mv::focus_group_counts();
                        const Shot kGrp = run(true, afterBreak(how));
                        const mv::FocusGroupCounts k1 = mv::focus_group_counts();
                        const int kErr = errors("focus groups: a bundle or ClearState");
                        const uint64_t kept5 = k1.kept[5] - k0.kept[5];
                        const int kd = diff(kPer.focus, kGrp.focus) + diff(kPer.eyes, kGrp.eyes);
                        if (how == 0) {
                            ctlKeptB = kept5;
                            continue;
                        }
                        const bool ok = kd == 0 && kept5 == 4 && !kErr;
                        keepFailed += ok ? 0 : 1;
                        std::printf(
                            "d3d12 multiview gate focus-group keep %s: kept_per_draw=%llu diff=%d errors=%d -> %s\n",
                            how == 1 ? "a bundle" : "ClearState", static_cast<unsigned long long>(kept5), kd, kErr,
                            ok ? "PASS" : "CHECK (see the numbers)");
                    }
                    std::printf(
                        "d3d12 multiview gate focus-group keep control: neither in the list, kept_per_draw=%llu -> "
                        "%s\n",
                        static_cast<unsigned long long>(ctlKeptB), ctlKeptB == 0 ? "FAIL as it must" : "CHECK");
                    check(keepFailed == 0 && ctlKeptB == 0,
                          "focus groups: after a bundle or ClearState the list's stereo draws are drawn per draw, the "
                          "same");
                }
                // Two lists recorded at once on two threads, each with its own groups: as per draw.
                {
                    auto twoLists = [&](bool grouped, bool threads) {
                        mv::set_focus_group(grouped);
                        if (threads) {
                            std::thread ta([&] { mix(gl.Get()); });
                            std::thread tb([&] { mixEi(glB.Get()); });
                            ta.join();
                            tb.join();
                        } else {
                            mix(gl.Get());
                            mixEi(glB.Get());
                        }
                        submit(gl.Get());
                        const Shot a = shot();
                        submit(glB.Get());
                        return std::make_pair(a, shot());
                    };
                    const auto per2 = twoLists(false, false);
                    const mv::FocusGroupCounts t0 = mv::focus_group_counts();
                    const auto grp2 = twoLists(true, true);
                    const mv::FocusGroupCounts t1 = mv::focus_group_counts();
                    const int tErr = errors("focus groups: two threads");
                    const int td2 = diff(per2.first.focus, grp2.first.focus) + diff(per2.first.eyes, grp2.first.eyes) +
                                    diff(per2.second.focus, grp2.second.focus) +
                                    diff(per2.second.eyes, grp2.second.eyes);
                    const bool tOk = td2 == 0 && t1.groups - t0.groups == 3 && !tErr;
                    std::printf("d3d12 multiview gate focus-group two threads: groups=%llu diff=%d errors=%d -> %s\n",
                                static_cast<unsigned long long>(t1.groups - t0.groups), td2, tErr,
                                tOk ? "PASS" : "CHECK (see the numbers)");
                    const int tc = diff(per2.first.focus, per2.second.focus);
                    std::printf(
                        "d3d12 multiview gate focus-group two threads control: the two lists' focus views differ "
                        "%d -> %s\n",
                        tc, tc > 0 ? "FAIL as it must" : "CHECK (the lists drew the same)");
                    check(tOk && tc > 0, "focus groups: two lists recorded at once on two threads, each as per draw");
                    mv::set_focus_group(true);
                }
                // A flush hook refused: groups off (per draw, the same bytes), the state hooks and stages kept in.
                {
                    const bool stillIn = mv::focus_group_rehook(true);
                    const mv::FocusGroupCounts f0 = mv::focus_group_counts();
                    const Shot refusedShot = run(true, mix);
                    const mv::FocusGroupCounts f1 = mv::focus_group_counts();
                    const bool again = mv::focus_group_rehook(false);
                    const Shot back = run(true, mix);
                    const mv::FocusGroupCounts f2 = mv::focus_group_counts();
                    const int fErr = errors("focus groups: a flush hook refused");
                    const int fd2 = diff(perDraw.focus, refusedShot.focus) + diff(perDraw.eyes, refusedShot.eyes) +
                                    diff(perDraw.focus, back.focus);
                    const bool fOk = stillIn && again && f1.groups == f0.groups && fd2 == 0 && !fErr &&
                                     !log_last("a flush hook refused").empty();
                    std::printf(
                        "d3d12 multiview gate focus-group hooks refused: state hooks in=%d, groups=%llu, diff=%d "
                        "errors=%d -> %s\n",
                        stillIn, static_cast<unsigned long long>(f1.groups - f0.groups), fd2, fErr,
                        fOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf("     log: %s\n", log_last("a flush hook refused").c_str());
                    std::printf("d3d12 multiview gate focus-group hooks refused control: in again, groups=%llu -> %s\n",
                                static_cast<unsigned long long>(f2.groups - f1.groups),
                                f2.groups - f1.groups == 1 ? "FAIL as it must" : "CHECK");
                    check(fOk && f2.groups - f1.groups == 1,
                          "focus groups: a refused flush hook turns groups off only, the state hooks stay in");
                }
                // A flush hook refused part-way at a first install (the 5th slot; the later ones never reached): out
                // and in again, every slot ours and groups in, none taken as "left in". Control: the old rule (a slot
                // never hooked taken as left in going out): in again with slots missing, groups said to be in.
                {
                    const auto refusedThenAgain = [&](bool oldRule, bool& groupsRefused, bool& groupsAgain, int& ours,
                                                      int& total, int& left) {
                        mv::focus_group_null_left_rule(oldRule);
                        const int left0 = log_count_here("left in as a pass-through");
                        mv::focus_group_refuse_slot(4);
                        mv::focus_group_rehook(false);
                        groupsRefused = mv::focus_group_hooks_in();
                        mv::focus_group_refuse_slot(-1);
                        mv::focus_group_rehook(false);
                        groupsAgain = mv::focus_group_hooks_in();
                        ours = mv::focus_group_slots_ours(total);
                        left = log_count_here("left in as a pass-through") - left0;
                        mv::focus_group_null_left_rule(false);
                    };
                    bool gRef = true, gAgain = false, cRef = true, cAgain = false;
                    int ours = 0, total = 0, left = 0, cOurs = 0, cTotal = 0, cLeft = 0;
                    refusedThenAgain(false, gRef, gAgain, ours, total, left);
                    const Shot slotShot = run(true, mix);
                    refusedThenAgain(true, cRef, cAgain, cOurs, cTotal, cLeft);
                    mv::focus_group_rehook(false);  // (the control's missing slots patched in again)
                    int afterTotal = 0;
                    const int afterOurs = mv::focus_group_slots_ours(afterTotal);
                    const int sErr = errors("focus groups: a flush hook refused part-way");
                    const int sd = diff(perDraw.focus, slotShot.focus) + diff(perDraw.eyes, slotShot.eyes);
                    const bool sOk = !gRef && gAgain && total > 5 && ours == total && left == 0 && sd == 0 && !sErr &&
                                     afterOurs == afterTotal;
                    std::printf(
                        "d3d12 multiview gate focus-group slot refused part-way: groups while refused=%d; out and in "
                        "again: groups=%d, slots ours %d of %d, left in=%d, diff=%d errors=%d -> %s\n",
                        gRef, gAgain, ours, total, left, sd, sErr, sOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf(
                        "d3d12 multiview gate focus-group slot refused part-way control: a never-hooked slot taken as "
                        "left in: groups=%d with slots ours %d of %d, left in=%d -> %s\n",
                        cAgain, cOurs, cTotal, cLeft,
                        cAgain && cOurs < cTotal ? "FAIL as it must" : "CHECK (no slot missing)");
                    check(sOk && cAgain && cOurs < cTotal,
                          "focus groups: a slot never hooked isn't left in; out and in again hooks every slot");
                }
                // Another hook taking one of our slots after ours: going out leaves ours in under it (a pass-through),
                // its hook kept; in again, nothing patched over it.
                {
                    static void(STDMETHODCALLTYPE * otherOrig)(ID3D12GraphicsCommandList*, const FLOAT*) = nullptr;
                    static std::atomic<int> otherCalls{0};
                    struct Other {
                        static void STDMETHODCALLTYPE hook(ID3D12GraphicsCommandList* l, const FLOAT* f) {
                            ++otherCalls;
                            otherOrig(l, f);
                        }
                    };
                    void** vt = *reinterpret_cast<void***>(gl.Get());
                    const size_t slot = simqvfr_slot_OMSetBlendFactor();
                    auto write = [&](void* v) {
                        DWORD old = 0;
                        VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old);
                        vt[slot] = v;
                        VirtualProtect(&vt[slot], sizeof(void*), old, &old);
                    };
                    const int leftBefore = log_count_here("left in as a pass-through");
                    mv::focus_group_rehook(false);  // (the control: nothing on top, nothing left in)
                    const int leftCtl = log_count_here("left in as a pass-through") - leftBefore;
                    otherOrig = reinterpret_cast<decltype(otherOrig)>(vt[slot]);
                    write(reinterpret_cast<void*>(&Other::hook));
                    mv::focus_group_rehook(false);
                    const int leftN = log_count_here("left in as a pass-through") - leftBefore;
                    const bool otherKept = vt[slot] == reinterpret_cast<void*>(&Other::hook);
                    otherCalls = 0;
                    const Shot under = run(true, mix);
                    const int calls = otherCalls.load();
                    write(reinterpret_cast<void*>(otherOrig));  // (the other hook goes: ours under it again on top)
                    mv::focus_group_rehook(false);
                    const Shot after = run(true, mix);
                    const int oErr = errors("focus groups: a slot taken after ours");
                    const int od = diff(perDraw.focus, under.focus) + diff(perDraw.focus, after.focus);
                    const bool oOk = leftN == 1 && otherKept && calls > 0 && od == 0 && !oErr;
                    std::printf(
                        "d3d12 multiview gate focus-group slot taken after ours: left in=%d, the other's hook kept=%d "
                        "(called %d times), diff=%d errors=%d -> %s\n",
                        leftN, otherKept, calls, od, oErr, oOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf(
                        "d3d12 multiview gate focus-group slot taken after ours control: nothing on top, left in=%d "
                        "-> %s\n",
                        leftCtl, leftCtl == 0 ? "FAIL as it must" : "CHECK");
                    check(oOk && leftCtl == 0,
                          "focus groups: going out never removes a hook another took over ours (ours left in)");
                }

                // 2. N draws in one pass: 2 target binds grouped, 2N per draw.
                constexpr int kN = 16;
                auto many = [&](int n, const std::function<void(ID3D12GraphicsCommandList*)>& between, bool barrier) {
                    return [&, n, between, barrier](ID3D12GraphicsCommandList* l) {
                        begin(l, psoColour.Get());
                        for (int k = 0; k < n; ++k) {
                            consts(l, 0.05f * (k % 8), 0.04f * (k % 7), 0.05f * (k % 19), 0.03f * (k % 31));
                            l->DrawInstanced(4, 2, 0, 0);
                            if (k == 0 && between) {
                                between(l);
                                l->SetPipelineState(psoColour.Get());  // (a dispatch's pipeline replaced it)
                            }
                        }
                        end(l, barrier);
                    };
                };
                const mv::FocusGroupCounts n0 = mv::focus_group_counts();
                const Shot nPer = run(false, many(kN, nullptr, true));
                const mv::FocusGroupCounts n1 = mv::focus_group_counts();
                const Shot nGrouped = run(true, many(kN, nullptr, true));
                const mv::FocusGroupCounts n2 = mv::focus_group_counts();
                const int nErr = errors("focus groups: N draws");
                const uint64_t nBindsPer = n1.binds - n0.binds, nBindsGrouped = n2.binds - n1.binds;
                // (per draw: a bind and a restore each, the last restore left to the game's next targets)
                const bool nOk = nBindsPer == 2 * kN - 1 && nBindsGrouped == 2 &&
                                 diff(nPer.focus, nGrouped.focus) == 0 && diff(nPer.eyes, nGrouped.eyes) == 0 && !nErr;
                std::printf(
                    "d3d12 multiview gate focus-group switches: %d draws in one pass, binds grouped=%llu per_draw=%llu "
                    "focus_diff=%d errors=%d -> %s\n",
                    kN, static_cast<unsigned long long>(nBindsGrouped), static_cast<unsigned long long>(nBindsPer),
                    diff(nPer.focus, nGrouped.focus), nErr, nOk ? "PASS" : "CHECK (see the numbers)");
                check(nOk, "focus groups: N focus draws in one pass bind the focus textures' targets twice, not 2N");

                // 3. One gate per reason a group is drawn: X between two draws (or the list's close, or the group
                // full), grouped against per draw; the state after the replay as the list had it (the draw after X
                // sets nothing but its constants).
                mv::FocusSource fsrc;
                struct Reason {
                    const char* name;
                    int why;
                    std::function<void(ID3D12GraphicsCommandList*)> x;
                    int n = 2;
                    bool barrier = true;
                };
                ComPtr<ID3D12GraphicsCommandList2> gl2;
                gl.As(&gl2);
                const std::vector<Reason> reasons = {
                    {"targets", 0, [&](ID3D12GraphicsCommandList* l) { l->OMSetRenderTargets(1, &rtv, FALSE, &dsv); }},
                    {"barrier", 1,
                     [&](ID3D12GraphicsCommandList* l) {
                         D3D12_RESOURCE_BARRIER b{};
                         b.Transition = {scratch.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                         D3D12_RESOURCE_STATE_GENERIC_READ};
                         l->ResourceBarrier(1, &b);
                         std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                         l->ResourceBarrier(1, &b);
                     }},
                    {"copy", 2,
                     [&](ID3D12GraphicsCommandList* l) {
                         l->CopyBufferRegion(scratch2.Get(), 0, scratch.Get(), 0, 16);
                     }},
                    {"resolve", 3,
                     [&](ID3D12GraphicsCommandList* l) {
                         l->ResolveSubresource(single.Get(), 0, msaa.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
                     }},
                    {"clear", 4,
                     [&](ID3D12GraphicsCommandList* l) {
                         const float c[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                         l->ClearRenderTargetView(rtv, c, 0, nullptr);
                     }},
                    {"dispatch", 5,
                     [&](ID3D12GraphicsCommandList* l) {
                         l->SetComputeRootSignature(csRoot.Get());
                         l->SetPipelineState(psoCs.Get());
                         l->Dispatch(1, 1, 1);
                     }},
                    {"draw", 6,
                     [&](ID3D12GraphicsCommandList* l) {
                         l->SetPipelineState(psoOne.Get());
                         l->DrawInstanced(4, 1, 0, 0);
                     }},
                    {"query", 7,
                     [&](ID3D12GraphicsCommandList* l) {
                         l->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
                         l->EndQuery(queries.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
                     }},
                    {"heaps", 8,
                     [&](ID3D12GraphicsCommandList* l) {
                         ID3D12DescriptorHeap* heaps[] = {srvHeap.Get()};
                         l->SetDescriptorHeaps(1, heaps);
                     }},
                    {"bundle", 9, [&](ID3D12GraphicsCommandList* l) { l->ExecuteBundle(bundle.Get()); }},
                    {"immediate", 10,
                     [&](ID3D12GraphicsCommandList*) {
                         const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp{scratch2->GetGPUVirtualAddress(), 7};
                         if (gl2) gl2->WriteBufferImmediate(1, &wp, nullptr);
                     }},
                    {"raster", 11, [&](ID3D12GraphicsCommandList* l) { l->RSSetScissorRects(2, gs); }},
                    {"ours", 12, [&](ID3D12GraphicsCommandList* l) { mv::focus_source(l, colour.Get(), fsrc); }},
                    {"close", 13, nullptr, 2, false},
                    {"full", 14, nullptr, 2050, true},
                };
                int reasonsFailed = 0;
                Shot clearPer;
                for (const Reason& re : reasons) {
                    const Shot a = run(false, many(re.n, re.x, re.barrier));
                    const mv::FocusGroupCounts r0 = mv::focus_group_counts();
                    const Shot b = run(true, many(re.n, re.x, re.barrier));
                    const mv::FocusGroupCounts r1 = mv::focus_group_counts();
                    if (re.why == 4) clearPer = a;
                    const int rErr = errors(re.name);
                    const uint64_t got = r1.flushes[re.why] - r0.flushes[re.why];
                    const int rfd = diff(a.focus, b.focus), rdd = diff(a.depthTex, b.depthTex),
                              red = diff(a.eyes, b.eyes);
                    const bool ok = got >= 1 && rfd == 0 && rdd == 0 && red == 0 && !rErr;
                    reasonsFailed += ok ? 0 : 1;
                    std::printf(
                        "d3d12 multiview gate focus-group flush %s: drawn_at_it=%llu focus_diff=%d depth_diff=%d "
                        "eyes_diff=%d errors=%d -> %s\n",
                        re.name, static_cast<unsigned long long>(got), rfd, rdd, red, rErr,
                        ok ? "PASS" : "CHECK (see the numbers)");
                }
                check(reasonsFailed == 0,
                      "focus groups: each reason draws the group first, exactly as per draw, the state put back");
                // Control: the clear left out (its group drawn after the clear): the first draw survives it.
                mv::focus_group_test(1u << 4);
                const Shot clearMissed = run(true, many(2, reasons[4].x, true));
                mv::focus_group_test(0);
                errors("focus groups: the clear control");
                const int cmd = diff(clearPer.focus, clearMissed.focus);
                std::printf("d3d12 multiview gate focus-group flush control: the clear left out, focus_diff=%d -> %s\n",
                            cmd, cmd > 0 ? "FAIL as it must" : "CHECK (it matched)");
                check(cmd > 0, "focus groups: a reason left out (the clear) changes the focus views");

                // 4. Live: grouped, off, grouped again (each list takes the key at its reset): the same bytes.
                const mv::FocusGroupCounts l0 = mv::focus_group_counts();
                const Shot liveA = run(true, mix);
                const mv::FocusGroupCounts l1 = mv::focus_group_counts();
                const Shot liveB = run(false, mix);
                const mv::FocusGroupCounts l2c = mv::focus_group_counts();
                const Shot liveC = run(true, mix);
                const mv::FocusGroupCounts l3 = mv::focus_group_counts();
                // (taken at the reset: switched off after it, the list still groups its draws)
                mv::set_focus_group(true);
                const mv::FocusGroupCounts l4 = mv::focus_group_counts();
                begin(gl.Get(), psoColour.Get());
                mv::set_focus_group(false);
                for (int k = 0; k < 4; ++k) {
                    consts(gl.Get(), 0.01f * k, 0.0f, 0.2f * k, 0.5f);
                    gl->DrawInstanced(4, 2, 0, 0);
                }
                end(gl.Get(), true);
                submit(gl.Get());
                const uint64_t latched = mv::focus_group_counts().groups - l4.groups;
                mv::set_focus_group(true);
                const int liveErr = errors("focus groups: live");
                const bool liveOk = diff(liveA.focus, perDraw.focus) == 0 && diff(liveB.focus, perDraw.focus) == 0 &&
                                    diff(liveC.focus, perDraw.focus) == 0 && l1.groups - l0.groups == 1 &&
                                    l2c.groups == l1.groups && l3.groups - l2c.groups == 1 && latched == 1 && !liveErr;
                std::printf(
                    "d3d12 multiview gate focus-group live: on groups=%llu, off groups=%llu, on again groups=%llu, "
                    "switched off after a reset groups=%llu, focus_diff=%d,%d,%d errors=%d -> %s\n",
                    static_cast<unsigned long long>(l1.groups - l0.groups),
                    static_cast<unsigned long long>(l2c.groups - l1.groups),
                    static_cast<unsigned long long>(l3.groups - l2c.groups), static_cast<unsigned long long>(latched),
                    diff(liveA.focus, perDraw.focus), diff(liveB.focus, perDraw.focus),
                    diff(liveC.focus, perDraw.focus), liveErr, liveOk ? "PASS" : "CHECK (see the numbers)");
                check(liveOk, "focus groups: switched off and on between lists, each list drawn its way, the same");
                std::this_thread::sleep_for(std::chrono::milliseconds(1100));  // (the per-second line, as a run has it)
                mv::frame_from(g, 3.0, 0);
                std::printf("     log: %s\n", log_last_here("focus groups: last second").c_str());
                std::printf("     log: %s\n", log_last("of the split draws grouped").c_str());

                // 5. The CPU a recording takes (not submitted): 512 focus draws per draw against grouped.
                auto record_us = [&](bool g2) {
                    mv::set_focus_group(g2);
                    double best = 1e30;
                    for (int k = 0; k < 5; ++k) {
                        const auto t0 = std::chrono::steady_clock::now();
                        many(512, nullptr, true)(gl.Get());
                        const double us =
                            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
                        best = std::min(best, us);
                        submit(gl.Get());
                    }
                    return best / 512.0;
                };
                const double usPer = record_us(false), usGrouped = record_us(true);
                errors("focus groups: CPU");
                std::printf(
                    "note focus groups: recording CPU (WARP's list, best of 5, 512 focus draws): per draw %.2f us a "
                    "draw, grouped %.2f us a draw (the replay at the barrier included)\n",
                    usPer, usGrouped);
                mv::set_focus_group(true);
            }
            if (mv::focus_ready()) {  // The focus image the compositor shows: the focus views at full size (once shown at all).
                ID3D12Resource* img = nullptr;
                D3D12_RESOURCE_STATES ist{};
                const bool got = mv::debug_image(img, ist) && img;
                const bool full = got && img->GetDesc().Width == 2 * fw && img->GetDesc().Height == fh;
                const int imgErr = errors("focus textures: the focus image");
                std::printf("d3d12 multiview gate focus-textures image: %llux%u (focus views %ux%u) errors=%d -> %s\n",
                            got ? static_cast<unsigned long long>(img->GetDesc().Width) : 0ull,
                            got ? img->GetDesc().Height : 0u, 2 * fw, fh, imgErr, full && !imgErr ? "PASS" : "CHECK");
                check(full && !imgErr, "focus textures: the focus image at the focus views' full size");
            }

