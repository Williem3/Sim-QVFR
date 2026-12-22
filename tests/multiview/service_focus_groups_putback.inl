// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus groups after an ended render pass, the put-back of a group, the last ExecuteIndirect's state and the
// draws kept per draw.
                // A render pass ended earlier in the list (a non-room target): the stereo draws after it grouped.
                {
                    ComPtr<ID3D12GraphicsCommandList4> gl4;
                    gl.As(&gl4);
                    ComPtr<ID3D12Resource> rpTex;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pxd,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&rpTex));
                    D3D12_CPU_DESCRIPTOR_HANDLE rpRtv = gRtvHeap->GetCPUDescriptorHandleForHeapStart();
                    rpRtv.ptr += 2 * rtvStep;
                    r.device->CreateRenderTargetView(rpTex.Get(), nullptr, rpRtv);
                    D3D12_RENDER_PASS_RENDER_TARGET_DESC rpd{};
                    rpd.cpuDescriptor = rpRtv;
                    rpd.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
                    rpd.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
                    constexpr int kRp = 8;
                    auto passThen = [&](ID3D12GraphicsCommandList* l) {
                        begin(l, psoColour.Get());
                        gl4->BeginRenderPass(1, &rpd, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
                        gl4->EndRenderPass();
                        l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                        for (int k = 0; k < kRp; ++k) {
                            consts(l, 0.04f * k, 0.03f * (k % 3), 0.1f * k, 0.5f);
                            l->DrawInstanced(4, 2, 0, 0);
                        }
                        end(l, true);
                    };
                    const Shot rpPer = run(false, passThen);
                    const mv::FocusGroupCounts p0 = mv::focus_group_counts();
                    const Shot rpGrp = run(true, passThen);
                    const mv::FocusGroupCounts p1 = mv::focus_group_counts();
                    mv::focus_group_test(1u << 28);
                    run(true, passThen);
                    const mv::FocusGroupCounts p2 = mv::focus_group_counts();
                    mv::focus_group_test(0);
                    const int rpErr = errors("focus groups: a render pass before");
                    const int rpd2 = diff(rpPer.focus, rpGrp.focus) + diff(rpPer.eyes, rpGrp.eyes);
                    const uint64_t rpKept = p1.kept[1] - p0.kept[1], rpGroups = p1.groups - p0.groups,
                                   rpBinds = p1.binds - p0.binds, ctlKept = p2.kept[1] - p1.kept[1];
                    const bool rpOk = gl4 && rpd2 == 0 && rpKept == 0 && rpGroups == 1 && rpBinds == 2 && !rpErr;
                    std::printf(
                        "d3d12 multiview gate focus-group render pass: %d draws after a render pass ended: groups=%llu "
                        "binds=%llu kept_render_pass=%llu diff=%d errors=%d -> %s\n",
                        kRp, static_cast<unsigned long long>(rpGroups), static_cast<unsigned long long>(rpBinds),
                        static_cast<unsigned long long>(rpKept), rpd2, rpErr,
                        rpOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf(
                        "d3d12 multiview gate focus-group render pass control: its end not followed, "
                        "kept_render_pass=%llu "
                        "-> %s\n",
                        static_cast<unsigned long long>(ctlKept), ctlKept == kRp ? "FAIL as it must" : "CHECK");
                    check(rpOk && ctlKept == kRp,
                          "focus groups: a list's stereo draws after a render pass ended are grouped (its end hooked)");
                    // EndRenderPass refused at instance creation: the instance stands, focus groups off (per draw, the
                    // same image). Control: the old rule (its refusal failed the whole instance).
                    const bool grpRefused = mv::focus_group_end_pass_refused(true);
                    const mv::FocusGroupCounts e0 = mv::focus_group_counts();
                    const Shot epShot = run(true, passThen);
                    const mv::FocusGroupCounts e1 = mv::focus_group_counts();
                    const std::string epLine = log_last("EndRenderPass isn't hooked");
                    const bool grpBack = mv::focus_group_end_pass_refused(false);
                    const Shot epBack = run(true, passThen);
                    const mv::FocusGroupCounts e2 = mv::focus_group_counts();
                    const int epErr = errors("focus groups: EndRenderPass refused");
                    const int epd = diff(rpPer.focus, epShot.focus) + diff(rpPer.eyes, epShot.eyes) +
                                    diff(rpPer.focus, epBack.focus);
                    bool groupsNew = true;
                    const bool beginOk = true, endOk = false;
                    const bool instNew = mv::render_pass_hooks(beginOk, endOk, groupsNew);
                    const bool instOld = beginOk && endOk;  // (the old rule: both in early()'s one chain)
                    const bool epOk = !grpRefused && e1.groups == e0.groups && grpBack && e2.groups - e1.groups == 1 &&
                                      epd == 0 && !epErr && !epLine.empty() && instNew && !groupsNew;
                    std::printf(
                        "d3d12 multiview gate focus-group end pass refused: instance stands=%d, groups in=%d, "
                        "groups=%llu (hooked again: %llu), diff=%d errors=%d -> %s\n",
                        instNew, grpRefused, static_cast<unsigned long long>(e1.groups - e0.groups),
                        static_cast<unsigned long long>(e2.groups - e1.groups), epd, epErr,
                        epOk ? "PASS" : "CHECK (see the numbers)");
                    std::printf("     log: %s\n", epLine.c_str());
                    std::printf(
                        "d3d12 multiview gate focus-group end pass refused control: the old rule, instance "
                        "stands=%d -> %s\n",
                        instOld, !instOld ? "FAIL as it must" : "CHECK");
                    check(epOk && !instOld,
                          "focus groups: a refused EndRenderPass turns focus groups off, never the instance");
                }
                // The put-back: a group drawn by a reason that binds no targets of the game's (a scissor set, a query),
                // the draws after it relying on the root signature (changed inside the group), root constants, a
                // root CBV and SRV, a table, the vertex and index buffers, the blend factor, the topology and the
                // pipeline as the game set them.
                constexpr char kPutPs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
cbuffer Tint : register(b1) { float4 tint; };
ByteAddressBuffer extra : register(t0);
Texture2D<float4> tex : register(t1);
float4 main(float4 pos : SV_Position) : SV_Target {
    return tint + asfloat(extra.Load4(0)) * 0.5 + tex.Load(int3(0, 0, 0)) * 0.25 + float4(0, 0, shift.z, 0);
})";
                constexpr char kHighVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, float2 o : OFFSET, uint id : SV_InstanceID) {
    VOut v;
    v.pos = float4(p + shift.xy + o, 0.5, 1.0);
    v.inst = id >> 1;
    v.vp = id & 1;
    return v;
})";
                const auto putPs = dxil::compile_hlsl(kPutPs, psArgs, &err);
                const auto highVs =
                    dxil::compile_hlsl(kHighVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
                const D3D12_DESCRIPTOR_RANGE range3{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
                D3D12_ROOT_PARAMETER rp3[4] = {};
                rp3[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                rp3[0].Constants = {0, 0, 4};
                rp3[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                rp3[1].Descriptor = {1, 0};
                rp3[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                rp3[2].Descriptor = {0, 0};
                rp3[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                rp3[3].DescriptorTable = {1, &range3};
                const std::vector<uint8_t> root3Blob =
                    serialize({4, rp3, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
                ComPtr<ID3D12RootSignature> root3;
                r.device->CreateRootSignature(0, root3Blob.data(), root3Blob.size(), IID_PPV_ARGS(&root3));
                const uint64_t twinsP0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused),
                               madeP0 = mv::count(mv::kTwinsMade);
                uint64_t hitsP0 = 0, missesP0 = 0;
                mv::twin_queue(hitsP0, missesP0);
                const ComPtr<ID3D12PipelineState> psoPut = gpso(root3.Get(), putPs, 0, DXGI_FORMAT_D32_FLOAT),
                                                  psoPutBlend = gpso(root3.Get(), putPs, 1, DXGI_FORMAT_D32_FLOAT);
                ComPtr<ID3D12PipelineState> psoHigh;
                {
                    const D3D12_INPUT_ELEMENT_DESC hl[2] = {
                        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                        {"OFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 20, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC hd = pd;
                    hd.VS = {highVs.data(), highVs.size()};
                    hd.PS = {colourPs.data(), colourPs.size()};
                    hd.InputLayout = {hl, 2};
                    hd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
                    r.device->CreateGraphicsPipelineState(&hd, IID_PPV_ARGS(&psoHigh));
                }
                const auto twinsPBy = std::chrono::steady_clock::now() + std::chrono::seconds(120);
                while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) < twinsP0 + 3 &&
                       std::chrono::steady_clock::now() < twinsPBy)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                {  // (taken out of the absolute counts checked later, as the gates' twins above)
                    uint64_t hitsP1 = 0, missesP1 = 0;
                    mv::twin_queue(hitsP1, missesP1);
                    grpTwins += mv::count(mv::kTwinsMade) - madeP0;
                    grpHits += hitsP1 - hitsP0;
                    grpMisses += missesP1 - missesP0;
                }
                ComPtr<ID3D12Resource> putBuf;
                {
                    D3D12_RESOURCE_DESC pbd = ibuf->GetDesc();
                    pbd.Width = 1024;
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &pbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&putBuf));
                    float* pf = nullptr;
                    putBuf->Map(0, nullptr, reinterpret_cast<void**>(&pf));
                    std::memset(pf, 0, 1024);
                    const float tintA[4] = {0.1f, 0.2f, 0.0f, 1.0f}, tintB[4] = {0.3f, 0.0f, 0.1f, 1.0f},
                                extraA[4] = {0.2f, 0.1f, 0.4f, 0.0f}, extraB[4] = {0.0f, 0.3f, 0.2f, 0.0f};
                    std::memcpy(pf + 0, tintA, 16);     // (CBV A at 0)
                    std::memcpy(pf + 64, tintB, 16);    // (CBV B at 256)
                    std::memcpy(pf + 128, extraA, 16);  // (SRV A at 512)
                    std::memcpy(pf + 192, extraB, 16);  // (SRV B at 768)
                    // (the high slot's offsets: A at 896, B at 960, four vertices each)
                    const float offA[2] = {0.1f, 0.05f}, offB[2] = {-0.2f, 0.1f};
                    for (int v = 0; v < 4; ++v) {
                        std::memcpy(pf + 224 + 2 * v, offA, 8);
                        std::memcpy(pf + 240 + 2 * v, offB, 8);
                    }
                    putBuf->Unmap(0, nullptr);
                    uint16_t* ix = nullptr;
                    ibuf->Map(0, nullptr, reinterpret_cast<void**>(&ix));
                    const uint16_t one[4] = {0, 1, 2, 2};  // (ibv2: one triangle)
                    std::memcpy(ix + 8, one, sizeof(one));
                    ibuf->Unmap(0, nullptr);
                }
                const D3D12_GPU_VIRTUAL_ADDRESS putVa = putBuf->GetGPUVirtualAddress();
                const D3D12_INDEX_BUFFER_VIEW ibv2{ibuf->GetGPUVirtualAddress() + 16, 8, DXGI_FORMAT_R16_UINT};
                const D3D12_VERTEX_BUFFER_VIEW offVa{putVa + 896, 32, 8}, offVb{putVa + 960, 32, 8};
                auto putMix = [&](std::function<void(ID3D12GraphicsCommandList*)> x) {
                    return [&, x](ID3D12GraphicsCommandList* l) {
                        begin(l, psoColour.Get());
                        consts(l, 0.0f, 0.0f, 0.3f, 0.6f);
                        l->DrawInstanced(4, 2, 0, 0);
                        l->SetGraphicsRootSignature(root3.Get());
                        l->SetPipelineState(psoPut.Get());
                        consts(l, 0.05f, 0.02f, 0.4f, 0.1f);
                        l->SetGraphicsRootConstantBufferView(1, putVa);
                        l->SetGraphicsRootShaderResourceView(2, putVa + 512);
                        l->SetGraphicsRootDescriptorTable(3, srv0);
                        l->IASetVertexBuffers(0, 1, &vbv2);
                        l->IASetIndexBuffer(&ibv);
                        l->DrawIndexedInstanced(4, 2, 0, 0, 0);
                        l->SetGraphicsRootConstantBufferView(1, putVa + 256);
                        l->SetGraphicsRootShaderResourceView(2, putVa + 768);
                        l->SetGraphicsRootDescriptorTable(3, srv1);
                        l->IASetVertexBuffers(0, 1, &vbv);
                        l->IASetIndexBuffer(&ibv2);
                        l->SetPipelineState(psoPutBlend.Get());
                        const float bf2[4] = {0.25f, 0.75f, 0.25f, 0.25f};
                        l->OMSetBlendFactor(bf2);
                        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        consts(l, 0.1f, -0.1f, 0.7f, 0.2f);
                        x(l);  // (the group drawn here, all of the above set after its last draw; nothing set again)
                        // (one eye: a draw that isn't stereo, on the pipeline the game set before the group)
                        l->RSSetViewports(1, gv);
                        l->DrawIndexedInstanced(3, 1, 0, 0, 0);
                        l->RSSetViewports(2, gv);
                        l->DrawIndexedInstanced(3, 2, 0, 0, 0);
                        l->SetPipelineState(psoPut.Get());
                        l->DrawIndexedInstanced(3, 2, 0, 0, 0);
                        end(l, true);
                    };
                };
                const std::pair<const char*, std::function<void(ID3D12GraphicsCommandList*)>> putReasons[] = {
                    {"a scissor set", [&](ID3D12GraphicsCommandList* l) { l->RSSetScissorRects(2, gs); }},
                    {"a query", [&](ID3D12GraphicsCommandList* l) {
                         l->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
                         l->EndQuery(queries.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
                     }}};
                int putFailed = 0;
                Shot putPer;
                const bool putReady = psoPut && psoPutBlend && root3;
                for (const auto& [name, x] : putReasons) {
                    const Shot a = run(false, putMix(x));
                    const mv::FocusGroupCounts q0 = mv::focus_group_counts();
                    const Shot b = run(true, putMix(x));
                    const mv::FocusGroupCounts q1 = mv::focus_group_counts();
                    if (!putPer.focus.size()) putPer = a;
                    const int qErr = errors(name);
                    const int qf = diff(a.focus, b.focus), qd = diff(a.depthTex, b.depthTex), qe = diff(a.eyes, b.eyes);
                    const bool ok = putReady && qf == 0 && qd == 0 && qe == 0 && !qErr && q1.groups - q0.groups == 2 &&
                                    q1.draws - q0.draws == 4;
                    putFailed += ok ? 0 : 1;
                    std::printf(
                        "d3d12 multiview gate focus-group put-back %s: groups=%llu draws=%llu focus_diff=%d "
                        "depth_diff=%d eyes_diff=%d errors=%d -> %s\n",
                        name, static_cast<unsigned long long>(q1.groups - q0.groups),
                        static_cast<unsigned long long>(q1.draws - q0.draws), qf, qd, qe, qErr,
                        ok ? "PASS" : "CHECK (see the numbers)");
                }
                mv::focus_group_test(1u << 26);
                const Shot noPut = run(true, putMix(putReasons[0].second));
                mv::focus_group_test(0);
                errors("focus groups: the put-back control");
                const int npd = diff(putPer.eyes, noPut.eyes) + diff(putPer.focus, noPut.focus);
                std::printf(
                    "d3d12 multiview gate focus-group put-back control: the put-back left out, diff=%d -> "
                    "%s\n",
                    npd, npd > 0 ? "FAIL as it must" : "CHECK (it matched)");
                check(putFailed == 0 && npd > 0,
                      "focus groups: after a group drawn mid-pass, the draws relying on the root signature, constants, "
                      "root CBV and SRV, table, buffers, blend factor, topology and pipeline as the game set them draw "
                      "as per draw");
                // The last ExecuteIndirect of a group: what its signature sets (root constants, a root CBV, vertex
                // buffer slot 0, the index buffer) never set before it, then set by the game after it, then the group
                // drawn without new targets (a scissor set) or by a draw kept per draw (one eye). D3D12 resets them
                // after each call: the replay's call too, so the put-back must set the game's values again.
                {
                    D3D12_INDIRECT_ARGUMENT_DESC sp[5] = {};
                    sp[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
                    sp[0].Constant = {0, 0, 4};
                    sp[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
                    sp[1].ConstantBufferView.RootParameterIndex = 1;
                    sp[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
                    sp[2].VertexBuffer.Slot = 0;
                    sp[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
                    sp[4].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                    constexpr UINT kSp = 76;  // (16 constants, 8 CBV, 16 vertex buffer, 16 index buffer, 20 draw)
                    const D3D12_COMMAND_SIGNATURE_DESC spd{kSp, 5, sp, 0};
                    ComPtr<ID3D12CommandSignature> sigP;
                    if (root3) r.device->CreateCommandSignature(&spd, root3.Get(), IID_PPV_ARGS(&sigP));
                    ComPtr<ID3D12Resource> pArgs;
                    {
                        D3D12_RESOURCE_DESC ad = ibuf->GetDesc();
                        ad.Width = 256;
                        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ad,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                          IID_PPV_ARGS(&pArgs));
                        uint8_t* m8 = nullptr;
                        pArgs->Map(0, nullptr, reinterpret_cast<void**>(&m8));
                        std::memset(m8, 0, 256);
                        const float k[4] = {0.02f, 0.03f, 0.6f, 0.2f};
                        const D3D12_GPU_VIRTUAL_ADDRESS cbB = putVa + 256;
                        const D3D12_DRAW_INDEXED_ARGUMENTS dia{4, 2, 0, 0, 0};
                        std::memcpy(m8, k, 16);
                        std::memcpy(m8 + 16, &cbB, 8);
                        std::memcpy(m8 + 24, &vbv, 16);
                        std::memcpy(m8 + 40, &ibv, 16);
                        std::memcpy(m8 + 56, &dia, 20);
                        pArgs->Unmap(0, nullptr);
                    }
                    auto eiLast = [&](bool oneEye) {
                        return [&, oneEye](ID3D12GraphicsCommandList* l) {
                            ID3D12CommandAllocator* al = l == glB.Get() ? gbA.Get() : ga.Get();
                            al->Reset();
                            l->Reset(al, psoPut.Get());
                            const float clear[4] = {-1, -1, -1, -1};
                            l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                            l->ClearRenderTargetView(rtv, clear, 0, nullptr);
                            l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                            ID3D12DescriptorHeap* heaps[] = {srvHeap.Get()};
                            l->SetDescriptorHeaps(1, heaps);
                            l->SetGraphicsRootSignature(root3.Get());
                            l->RSSetScissorRects(2, gs);
                            l->RSSetViewports(2, gv);
                            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                            l->SetGraphicsRootShaderResourceView(2, putVa + 512);
                            l->SetGraphicsRootDescriptorTable(3, srv0);
                            l->ExecuteIndirect(sigP.Get(), 1, pArgs.Get(), 0, nullptr, 0);  // (opens the group)
                            consts(l, 0.1f, -0.05f, 0.3f, 0.4f);
                            l->SetGraphicsRootConstantBufferView(1, putVa);
                            l->IASetVertexBuffers(0, 1, &vbv2);
                            l->IASetIndexBuffer(&ibv2);
                            if (oneEye) {  // (a draw that isn't stereo: kept, the group drawn before it)
                                l->RSSetViewports(1, gv);
                                l->DrawIndexedInstanced(3, 1, 0, 0, 0);
                                l->RSSetViewports(2, gv);
                            } else {
                                l->RSSetScissorRects(2, gs);
                            }
                            l->DrawIndexedInstanced(4, 2, 0, 0, 0);  // (relies on all four as the game set them)
                            end(l, true);
                        };
                    };
                    int lastFailed = 0;
                    Shot lastPer;
                    uint64_t lastViews = 0;  // (root views put back: ours each group, and the game's CBV after it)
                    for (const bool oneEye : {false, true}) {
                        const char* name = oneEye ? "a one-eye draw" : "a scissor set";
                        const Shot a = run(false, eiLast(oneEye));
                        const mv::FocusGroupCounts q0 = mv::focus_group_counts();
                        const Shot b = run(true, eiLast(oneEye));
                        const mv::FocusGroupCounts q1 = mv::focus_group_counts();
                        if (!oneEye) lastPer = a;
                        const int qErr = errors(name);
                        const int qf = diff(a.focus, b.focus), qd = diff(a.depthTex, b.depthTex),
                                  qe = diff(a.eyes, b.eyes);
                        const uint64_t views = q1.viewsBack - q0.viewsBack;
                        if (!oneEye) lastViews = views;
                        const bool ok = sigP && pArgs && qf == 0 && qd == 0 && qe == 0 && !qErr &&
                                        q1.groups - q0.groups == 2 && q1.draws - q0.draws == 2 && views >= 1;
                        lastFailed += ok ? 0 : 1;
                        std::printf(
                            "d3d12 multiview gate focus-group last ei %s: groups=%llu draws=%llu views_back=%llu "
                            "focus_diff=%d depth_diff=%d eyes_diff=%d errors=%d -> %s\n",
                            name, static_cast<unsigned long long>(q1.groups - q0.groups),
                            static_cast<unsigned long long>(q1.draws - q0.draws),
                            static_cast<unsigned long long>(views), qf, qd, qe, qErr,
                            ok ? "PASS" : "CHECK (see the numbers)");
                    }
                    // Controls: the constants and buffers not marked (drawn: the game's next draw reads the reset);
                    // the root views not marked (recorded only, never drawn: it would read a null root CBV).
                    mv::focus_group_test(1u << 25);
                    const Shot noMark = run(true, eiLast(false));
                    mv::focus_group_test(1u << 24);
                    const mv::FocusGroupCounts v0 = mv::focus_group_counts();
                    mv::set_focus_group(true);
                    eiLast(false)(gl.Get());
                    const mv::FocusGroupCounts v1 = mv::focus_group_counts();
                    mv::focus_group_test(0);
                    errors("focus groups: the last ei controls");
                    const int nmd = diff(lastPer.eyes, noMark.eyes) + diff(lastPer.focus, noMark.focus);
                    const uint64_t nmv = v1.viewsBack - v0.viewsBack;
                    std::printf(
                        "d3d12 multiview gate focus-group last ei control: constants and buffers not marked, diff=%d "
                        "-> %s\n",
                        nmd, nmd > 0 ? "FAIL as it must" : "CHECK (it matched)");
                    std::printf(
                        "d3d12 multiview gate focus-group last ei control: root views not marked, views_back=%llu "
                        "(%llu marked) -> %s\n",
                        static_cast<unsigned long long>(nmv), static_cast<unsigned long long>(lastViews),
                        nmv + 1 == lastViews ? "FAIL as it must" : "CHECK (the game's CBV put back anyway)");
                    check(
                        lastFailed == 0 && nmd > 0 && nmv + 1 == lastViews,
                        "focus groups: after a group's last ExecuteIndirect, the constants, root CBV, vertex and index "
                        "buffers its signature sets and the game set again draw as per draw");
                }
                // Draws kept per draw: a pipeline writing a UAV, stream output bound, a widened flags pass keeping two
                // viewports. Each the same bytes as per draw, every stereo draw kept for its reason; control: the
                // plain list, none kept.
                {
                    constexpr char kUavPs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
RWByteAddressBuffer hits : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target {
    uint was;
    hits.InterlockedAdd(0, 1, was);
    return float4(shift.z, shift.w, 0.25, 1.0);
})";
                    D3D12_ROOT_PARAMETER rp4[2] = {};
                    rp4[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                    rp4[0].Constants = {0, 0, 4};
                    rp4[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                    rp4[1].Descriptor = {0, 0};
                    const std::vector<uint8_t> root4Blob =
                        serialize({2, rp4, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
                    ComPtr<ID3D12RootSignature> root4;
                    r.device->CreateRootSignature(0, root4Blob.data(), root4Blob.size(), IID_PPV_ARGS(&root4));
                    const auto uavPs = dxil::compile_hlsl(kUavPs, psArgs, &err);
                    const uint64_t twinsU0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused),
                                   madeU0 = mv::count(mv::kTwinsMade);
                    uint64_t hitsU0 = 0, missesU0 = 0;
                    mv::twin_queue(hitsU0, missesU0);
                    const ComPtr<ID3D12PipelineState> psoUav =
                        root4 ? gpso(root4.Get(), uavPs, 0, DXGI_FORMAT_D32_FLOAT) : nullptr;
                    const auto twinsUBy = std::chrono::steady_clock::now() + std::chrono::seconds(120);
                    while (psoUav && mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) < twinsU0 + 1 &&
                           std::chrono::steady_clock::now() < twinsUBy)
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    {  // (taken out of the absolute counts checked later, as the gates' twins above)
                        uint64_t hitsU1 = 0, missesU1 = 0;
                        mv::twin_queue(hitsU1, missesU1);
                        grpTwins += mv::count(mv::kTwinsMade) - madeU0;
                        grpHits += hitsU1 - hitsU0;
                        grpMisses += missesU1 - missesU0;
                    }
                    ComPtr<ID3D12Resource> uavBuf, soBuf;
                    {
                        D3D12_RESOURCE_DESC ud = ibuf->GetDesc();
                        ud.Width = 256;
                        ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud,
                                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(&uavBuf));
                        ud.Flags = D3D12_RESOURCE_FLAG_NONE;
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud,
                                                          D3D12_RESOURCE_STATE_STREAM_OUT, nullptr,
                                                          IID_PPV_ARGS(&soBuf));
                    }
                    constexpr int kKeptN = 3;
                    // 0 plain (the control), 1 a UAV writer, 2 stream output bound; two viewports: the plain list in a
                    // widened flags pass
                    auto keptList = [&](int how) {
                        return [&, how](ID3D12GraphicsCommandList* l) {
                            begin(l, psoColour.Get());
                            if (how == 1) {
                                l->SetGraphicsRootSignature(root4.Get());
                                l->SetPipelineState(psoUav.Get());
                                l->SetGraphicsRootUnorderedAccessView(1, uavBuf->GetGPUVirtualAddress());
                            }
                            if (how == 2) {
                                const D3D12_STREAM_OUTPUT_BUFFER_VIEW so{soBuf->GetGPUVirtualAddress(), 192,
                                                                         soBuf->GetGPUVirtualAddress() + 192};
                                l->SOSetTargets(0, 1, &so);
                            }
                            for (int k = 0; k < kKeptN; ++k) {
                                consts(l, 0.04f * k, 0.03f * k, 0.2f + 0.1f * k, 0.5f);
                                l->DrawInstanced(4, 2, 0, 0);
                            }
                            if (how == 2) l->SOSetTargets(0, 1, nullptr);
                            end(l, true);
                        };
                    };
                    constexpr int kKeepIndex[4] = {0, 3, 4, 2};  // (GroupKeep: UAV, stream output, two viewports)
                    const char* keptNames[4] = {"plain", "a UAV writer", "stream output", "two viewports"};
                    int keptFailed = 0;
                    uint64_t keptCtl = 0;
                    for (int how = 0; how < 4; ++how) {
                        const int list = how == 3 ? 0 : how;
                        if (how == 3) {
                            mv::set_flags_test_all(true);
                            mv::set_flags_fixes(false, true);
                        }
                        const Shot kPer = run(false, keptList(list));
                        const mv::FocusGroupCounts k0 = mv::focus_group_counts();
                        const Shot kGrp = run(true, keptList(list));
                        const mv::FocusGroupCounts k1 = mv::focus_group_counts();
                        if (how == 3) {
                            mv::set_flags_fixes(false, false);
                            mv::set_flags_test_all(false);
                        }
                        const int kErr = errors(keptNames[how]);
                        const int kd = diff(kPer.focus, kGrp.focus) + diff(kPer.eyes, kGrp.eyes) +
                                       diff(kPer.depthTex, kGrp.depthTex);
                        if (how == 0) {
                            for (int i = 1; i < 4; ++i) keptCtl += k1.kept[kKeepIndex[i]] - k0.kept[kKeepIndex[i]];
                            continue;
                        }
                        const uint64_t kept = k1.kept[kKeepIndex[how]] - k0.kept[kKeepIndex[how]];
                        const bool ok =
                            (how != 1 || psoUav) && kd == 0 && kept == kKeptN && !kErr && k1.draws == k0.draws;
                        keptFailed += ok ? 0 : 1;
                        std::printf(
                            "d3d12 multiview gate focus-group keep %s: kept_per_draw=%llu grouped=%llu diff=%d "
                            "errors=%d -> %s\n",
                            keptNames[how], static_cast<unsigned long long>(kept),
                            static_cast<unsigned long long>(k1.draws - k0.draws), kd, kErr,
                            ok ? "PASS" : "CHECK (see the numbers)");
                    }
                    std::printf(
                        "d3d12 multiview gate focus-group keep (UAV, stream output, two viewports) control: the plain "
                        "list, kept_per_draw=%llu -> %s\n",
                        static_cast<unsigned long long>(keptCtl), keptCtl == 0 ? "FAIL as it must" : "CHECK");
                    check(
                        keptFailed == 0 && keptCtl == 0,
                        "focus groups: a UAV-writing pipeline, stream output bound and a two-viewport flags pass keep "
                        "their stereo draws per draw, the same bytes");
                }
