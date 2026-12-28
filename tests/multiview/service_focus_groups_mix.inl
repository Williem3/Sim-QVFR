// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus groups against the per-draw way, byte for byte, over a pass of mixed draws and ExecuteIndirects, with
// their controls.
            // Focus groups ([experiment] ace_multiview_focus_group): a pass's focus draws recorded and drawn after its
            // eyes' draws in one bind of the focus textures' targets. Every gate compares against the per-draw way
            // (the key off), byte for byte: the focus textures (colour, depth) and the eyes.
            if (made) {
                constexpr char kGroupPs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
float4 main(float4 pos : SV_Position) : SV_Target { return float4(shift.z, shift.w, frac(pos.x * 0.37), 1.0); })";
                constexpr char kGroupTexPs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
Texture2D<float4> t : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target { return t.Load(int3(0, 0, 0)) + float4(0, 0, shift.z, 0); })";
                constexpr char kGroupCs[] = "[numthreads(1, 1, 1)] void main() {}";
                const std::vector<std::wstring> psArgs{L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"};
                const auto colourPs = dxil::compile_hlsl(kGroupPs, psArgs, &err);
                const auto texPs = dxil::compile_hlsl(kGroupTexPs, psArgs, &err);
                const auto oneVs =
                    dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
                const auto groupCs =
                    dxil::compile_hlsl(kGroupCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
                // A second root signature: the constants and a table of one SRV (a table set per draw).
                D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
                D3D12_ROOT_PARAMETER rp2[2] = {};
                rp2[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                rp2[0].Constants = {0, 0, 4};
                rp2[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                rp2[1].DescriptorTable = {1, &range};
                const std::vector<uint8_t> root2Blob =
                    serialize({2, rp2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
                ComPtr<ID3D12RootSignature> root2, csRoot;
                r.device->CreateRootSignature(0, root2Blob.data(), root2Blob.size(), IID_PPV_ARGS(&root2));
                const std::vector<uint8_t> csBlob = serialize({0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                r.device->CreateRootSignature(0, csBlob.data(), csBlob.size(), IID_PPV_ARGS(&csRoot));
                // (no stencil pass: a depth with a stencil plane is never a room, so no focus draw tests or writes
                // stencil; the stencil reference is logged, replayed and put back, but no pixel here can show it)
                ComPtr<ID3D12DescriptorHeap> gRtvHeap, srvHeap;
                D3D12_DESCRIPTOR_HEAP_DESC ghd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
                r.device->CreateDescriptorHeap(&ghd, IID_PPV_ARGS(&gRtvHeap));
                ghd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
                r.device->CreateDescriptorHeap(&ghd, IID_PPV_ARGS(&srvHeap));
                // Two 1x1 textures of their own colour (the table's two SRVs); a 2x MSAA pair to resolve. Made in
                // the state they are read in: WARP's GPU-based validation now and then loses a new texture's
                // barrier and falls back to its creation state for the rest of its life.
                D3D12_RESOURCE_DESC pxd = colour->GetDesc();
                pxd.Width = pxd.Height = 1;
                ComPtr<ID3D12Resource> px[2], msaa, single, scratch, scratch2;
                const UINT rtvStep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                const UINT srvStep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                for (int k = 0; k < 2; ++k) {
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pxd,
                                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                      IID_PPV_ARGS(&px[k]));
                    D3D12_CPU_DESCRIPTOR_HANDLE h = gRtvHeap->GetCPUDescriptorHandleForHeapStart();
                    h.ptr += k * rtvStep;
                    r.device->CreateRenderTargetView(px[k].Get(), nullptr, h);
                    D3D12_CPU_DESCRIPTOR_HANDLE sh = srvHeap->GetCPUDescriptorHandleForHeapStart();
                    sh.ptr += k * srvStep;
                    r.device->CreateShaderResourceView(px[k].Get(), nullptr, sh);
                }
                D3D12_RESOURCE_DESC md = pxd;
                md.Width = md.Height = 4;
                md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                md.SampleDesc = {2, 0};
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                                                  nullptr, IID_PPV_ARGS(&msaa));
                md.SampleDesc = {1, 0};
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                                                  nullptr, IID_PPV_ARGS(&single));
                D3D12_RESOURCE_DESC bd2 = ibuf->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd2, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                  nullptr, IID_PPV_ARGS(&scratch));
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd2, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&scratch2));
                ComPtr<ID3D12Resource> vb2;
                {  // (the quad moved right: a vertex buffer change between draws)
                    const float v2[8] = {-0.4f, -0.5f, -0.4f, 0.0f, 0.1f, -0.5f, 0.1f, 0.0f};
                    D3D12_RESOURCE_DESC vd = vb->GetDesc();
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                      nullptr, IID_PPV_ARGS(&vb2));
                    void* vm = nullptr;
                    vb2->Map(0, nullptr, &vm);
                    std::memcpy(vm, v2, sizeof(v2));
                    vb2->Unmap(0, nullptr);
                }
                ComPtr<ID3D12CommandAllocator> ga, gbA, bundleA;
                ComPtr<ID3D12GraphicsCommandList> gl, glB, bundle;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ga));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ga.Get(), nullptr, IID_PPV_ARGS(&gl));
                gl->Close();
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gbA));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gbA.Get(), nullptr, IID_PPV_ARGS(&glB));
                glB->Close();
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundleA));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundleA.Get(), nullptr,
                                            IID_PPV_ARGS(&bundle));
                bundle->Close();
                ComPtr<ID3D12QueryHeap> queries;
                const D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, 0};
                r.device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queries));
                {  // the two textures' colours
                    ga->Reset();
                    gl->Reset(ga.Get(), nullptr);
                    D3D12_RESOURCE_BARRIER b[2] = {};
                    for (int k = 0; k < 2; ++k)
                        b[k].Transition = {px[k].Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                           D3D12_RESOURCE_STATE_RENDER_TARGET};
                    gl->ResourceBarrier(2, b);
                    const float cA[4] = {0.25f, 0.5f, 0.0f, 1.0f}, cB[4] = {0.75f, 0.125f, 0.0f, 1.0f};
                    D3D12_CPU_DESCRIPTOR_HANDLE h = gRtvHeap->GetCPUDescriptorHandleForHeapStart();
                    gl->ClearRenderTargetView(h, cA, 0, nullptr);
                    h.ptr += rtvStep;
                    gl->ClearRenderTargetView(h, cB, 0, nullptr);
                    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    gl->ResourceBarrier(2, b);
                    gl->Close();
                    submit(gl.Get());
                }
                // The pipelines: the game's (depth LESS), and on the same shaders' pattern a colour from the
                // constants (depth LESS_EQUAL: the last of equal depth wins), blended by the blend factor (no
                // depth), reading the table, one view only.
                auto gpso = [&](ID3D12RootSignature* rs, const std::vector<uint8_t>& psb, int mode, DXGI_FORMAT ds,
                                const std::vector<uint8_t>* vsb = nullptr) {
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = pd;
                    d.pRootSignature = rs;
                    d.PS = {psb.data(), psb.size()};
                    if (vsb) d.VS = {vsb->data(), vsb->size()};
                    d.DSVFormat = ds;
                    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
                    if (mode == 1) {
                        D3D12_RENDER_TARGET_BLEND_DESC& bl = d.BlendState.RenderTarget[0];
                        bl.BlendEnable = TRUE;
                        bl.SrcBlend = D3D12_BLEND_BLEND_FACTOR;
                        bl.DestBlend = D3D12_BLEND_INV_BLEND_FACTOR;
                        bl.BlendOp = D3D12_BLEND_OP_ADD;
                        bl.SrcBlendAlpha = D3D12_BLEND_ONE;
                        bl.DestBlendAlpha = D3D12_BLEND_ZERO;
                        bl.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                        d.DepthStencilState.DepthEnable = FALSE;
                        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
                    }
                    ComPtr<ID3D12PipelineState> p;
                    r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
                    return p;
                };
                const uint64_t twins0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused),
                               made0 = mv::count(mv::kTwinsMade);
                uint64_t hits0 = 0, misses0 = 0;
                mv::twin_queue(hits0, misses0);
                const ComPtr<ID3D12PipelineState> psoColour = gpso(root.Get(), colourPs, 0, DXGI_FORMAT_D32_FLOAT),
                                                  psoBlend = gpso(root.Get(), colourPs, 1, DXGI_FORMAT_D32_FLOAT),
                                                  psoTex = gpso(root2.Get(), texPs, 0, DXGI_FORMAT_D32_FLOAT),
                                                  psoOne = gpso(root.Get(), colourPs, 0, DXGI_FORMAT_D32_FLOAT, &oneVs);
                ComPtr<ID3D12PipelineState> psoCs;
                {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                    cd.pRootSignature = csRoot.Get();
                    cd.CS = {groupCs.data(), groupCs.size()};
                    r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&psoCs));
                }
                const auto twinsUntil = std::chrono::steady_clock::now() + std::chrono::seconds(120);
                while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) < twins0 + 3 &&
                       std::chrono::steady_clock::now() < twinsUntil)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                {
                    uint64_t hits1 = 0, misses1 = 0;
                    mv::twin_queue(hits1, misses1);
                    grpTwins += mv::count(mv::kTwinsMade) - made0;
                    grpHits += hits1 - hits0;
                    grpMisses += misses1 - misses0;
                }
                const int setupErr = errors("focus groups: setup");
                std::printf(
                    "note focus groups: setup twins=%llu errors=%d (pipelines %d%d%d%d%d)\n",
                    static_cast<unsigned long long>(mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) - twins0),
                    setupErr, psoColour ? 1 : 0, psoBlend ? 1 : 0, psoTex ? 1 : 0, psoOne ? 1 : 0, psoCs ? 1 : 0);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8},
                    vbv2{vb2->GetGPUVirtualAddress(), sizeof(verts), 8};
                const D3D12_INDEX_BUFFER_VIEW ibv{ibuf->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
                D3D12_GPU_DESCRIPTOR_HANDLE srv0 = srvHeap->GetGPUDescriptorHandleForHeapStart(), srv1 = srv0;
                srv1.ptr += srvStep;
                const D3D12_VIEWPORT gv[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                              {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                const D3D12_RECT gs[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                auto consts = [&](ID3D12GraphicsCommandList* l, float x, float y, float a, float b) {
                    const float k[4] = {x, y, a, b};
                    l->SetGraphicsRoot32BitConstants(0, 4, k, 0);
                };
                // The pass's start: targets, clears, root signature, viewports, topology, vertex buffer.
                auto begin = [&](ID3D12GraphicsCommandList* l, ID3D12PipelineState* p) {
                    ID3D12CommandAllocator* al = l == glB.Get() ? gbA.Get() : ga.Get();  // (a second list's own)
                    al->Reset();
                    l->Reset(al, p);
                    const float clear[4] = {-1, -1, -1, -1};
                    l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                    l->ClearRenderTargetView(rtv, clear, 0, nullptr);
                    l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                    ID3D12DescriptorHeap* heaps[] = {srvHeap.Get()};
                    l->SetDescriptorHeaps(1, heaps);
                    l->SetGraphicsRootSignature(root.Get());
                    l->RSSetScissorRects(2, gs);
                    l->RSSetViewports(2, gv);
                    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    l->IASetVertexBuffers(0, 1, &vbv);
                };
                auto end = [&](ID3D12GraphicsCommandList* l, bool barrier) {
                    if (barrier) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        l->ResourceBarrier(1, &b);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        l->ResourceBarrier(1, &b);
                    }
                    l->Close();
                };
                // The mix: one pass of opaque, depth-equal, blended, indexed, indirect and table draws with the
                // pipeline, constants, vertex buffer, index buffer, blend factor, stencil reference and root
                // signature changed between them.
                auto mix = [&](ID3D12GraphicsCommandList* l) {
                    begin(l, pso.Get());
                    consts(l, 0, 0, 0, 0);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->SetPipelineState(psoColour.Get());
                    consts(l, 0.1f, 0.1f, 0.3f, 0.6f);
                    l->DrawInstanced(4, 2, 0, 0);
                    consts(l, 0.05f, 0.05f, 0.9f, 0.2f);
                    l->IASetIndexBuffer(&ibv);
                    l->DrawIndexedInstanced(4, 2, 0, 0, 0);
                    l->SetPipelineState(psoBlend.Get());
                    const float bf1[4] = {0.5f, 0.5f, 0.5f, 0.5f}, bf2[4] = {0.25f, 0.75f, 0.25f, 0.25f};
                    l->OMSetStencilRef(3);
                    l->OMSetBlendFactor(bf1);
                    consts(l, 0.08f, 0.0f, 0.7f, 0.1f);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->OMSetBlendFactor(bf2);
                    l->OMSetStencilRef(5);
                    consts(l, 0.02f, 0.06f, 0.2f, 0.9f);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->SetPipelineState(psoColour.Get());
                    l->IASetVertexBuffers(0, 1, &vbv2);
                    consts(l, 0.0f, 0.03f, 0.5f, 0.5f);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->IASetVertexBuffers(0, 1, &vbv);
                    consts(l, 0.04f, 0.02f, 0.6f, 0.3f);
                    l->ExecuteIndirect(eiSig.Get(), 1, eiArgs.Get(), 0, nullptr, 0);
                    l->SetGraphicsRootSignature(root2.Get());
                    l->SetPipelineState(psoTex.Get());
                    consts(l, 0.07f, 0.07f, 0.1f, 0.0f);
                    l->SetGraphicsRootDescriptorTable(1, srv0);
                    l->DrawInstanced(4, 2, 0, 0);
                    consts(l, 0.11f, 0.01f, 0.2f, 0.0f);
                    l->SetGraphicsRootDescriptorTable(1, srv1);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->SetGraphicsRootSignature(root.Get());
                    l->SetPipelineState(psoBlend.Get());
                    consts(l, 0.03f, 0.09f, 0.95f, 0.05f);
                    l->DrawInstanced(4, 2, 0, 0);
                    end(l, true);
                };
                struct Shot {
                    std::vector<uint8_t> focus, depthTex, eyes;
                };
                auto shot = [&]() {
                    Shot o;
                    UINT w = 0, h = 0;
                    o.focus = read_sub0(r, ct.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                    o.depthTex = read_sub0(r, dt.Get(), D3D12_RESOURCE_STATE_COMMON, 4, w, h);
                    const std::vector<float> e = read_slice(r, colour.Get(), 0);
                    o.eyes.resize(e.size() * 4);
                    std::memcpy(o.eyes.data(), e.data(), o.eyes.size());
                    return o;
                };
                auto diff = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                    if (a.size() != b.size() || a.empty()) return -1;
                    int n = 0;
                    for (size_t i = 0; i + 4 <= a.size(); i += 4) n += std::memcmp(&a[i], &b[i], 4) ? 1 : 0;
                    return n;
                };
                // A list recorded with grouping on or off (taken at its reset), submitted; its pixels.
                auto run = [&](bool grouped, const std::function<void(ID3D12GraphicsCommandList*)>& rec) {
                    mv::set_focus_group(grouped);
                    rec(gl.Get());
                    submit(gl.Get());
                    return shot();
                };
                char gline[400];
                // 1. The mix, per draw then grouped: the same bytes; one group per pass, two binds each.
                const mv::FocusGroupCounts m0 = mv::focus_group_counts();
                const Shot perDraw = run(false, mix);
                const mv::FocusGroupCounts m1 = mv::focus_group_counts();
                const Shot grouped = run(true, mix);
                const mv::FocusGroupCounts m2 = mv::focus_group_counts();
                const int mixErr = errors("focus groups: the mix");
                const int fd = diff(perDraw.focus, grouped.focus), dd = diff(perDraw.depthTex, grouped.depthTex),
                          ed = diff(perDraw.eyes, grouped.eyes);
                const uint64_t mixGroups = m2.groups - m1.groups, mixDraws = m2.draws - m1.draws,
                               bindsPer = m1.binds - m0.binds, bindsGrouped = m2.binds - m1.binds;
                int drawnPx = 0;  // (the focus texture isn't the clear colour there: the mix drew it)
                for (size_t i = 0; i + 16 <= grouped.focus.size(); i += 16) {
                    float f;
                    std::memcpy(&f, &grouped.focus[i], 4);
                    drawnPx += f != -1.0f ? 1 : 0;
                }
                const bool mixOk = fd == 0 && dd == 0 && ed == 0 && !mixErr && mixGroups == 1 && mixDraws == 10 &&
                                   bindsGrouped == 2 && bindsPer == 19 && drawnPx > 0;
                std::snprintf(gline, sizeof(gline),
                              "focus_diff=%d depth_diff=%d eyes_diff=%d drawn_px=%d groups=%llu draws=%llu "
                              "binds=%llu (per draw %llu) errors=%d",
                              fd, dd, ed, drawnPx, static_cast<unsigned long long>(mixGroups),
                              static_cast<unsigned long long>(mixDraws), static_cast<unsigned long long>(bindsGrouped),
                              static_cast<unsigned long long>(bindsPer), mixErr);
                std::printf("d3d12 multiview gate focus-group mix: %s -> %s\n", gline,
                            mixOk ? "PASS" : "CHECK (see the numbers)");
                check(mixOk,
                      "focus groups: opaque, depth-equal, blended, indexed, indirect and table draws with state "
                      "changes between them drawn grouped exactly as per draw, two binds a pass");
                // Controls: one captured state left out (the root constants), the order reversed.
                mv::focus_group_test(1u << 30);
                const Shot noConsts = run(true, mix);
                mv::focus_group_test(1u << 31);
                const Shot reversedShot = run(true, mix);
                mv::focus_group_test(0);
                errors("focus groups: the controls");
                const int ncd = diff(perDraw.focus, noConsts.focus), rvd = diff(perDraw.focus, reversedShot.focus);
                std::printf(
                    "d3d12 multiview gate focus-group mix control: root constants not replayed, focus_diff=%d -> %s\n",
                    ncd, ncd > 0 ? "FAIL as it must" : "CHECK (it matched)");
                std::printf("d3d12 multiview gate focus-group mix control: order reversed, focus_diff=%d -> %s\n", rvd,
                            rvd > 0 ? "FAIL as it must" : "CHECK (it matched)");
                check(ncd > 0 && rvd > 0, "focus groups: controls (constants left out, order reversed) differ");

                // 1b. ExecuteIndirects whose commands set state before their draw (ACE's scene: one root argument a
                // command, then the draw): root constants and a vertex buffer (root), constants and an index buffer
                // (root2), several commands a call, one with a count buffer; pipelines, tables, buffers and the root
                // signature changed between calls; draws after them that rely on what the ExecuteIndirect left (its
                // constants 0) and on what the game set again; a group drawn at a barrier just after one, and one
                // opened just after one. D3D12 resets what a signature sets after the call (a null buffer, constants 0).
                D3D12_INDIRECT_ARGUMENT_DESC sa[3] = {}, sb[3] = {};
                sa[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
                sa[0].Constant = {0, 0, 4};
                sa[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
                sa[1].VertexBuffer.Slot = 0;
                sa[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
                sb[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
                sb[0].Constant = {0, 2, 2};
                sb[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
                sb[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                constexpr UINT kSa = 48, kSb = 44, kSbAt = 256, kCountAt = 384;
                const D3D12_COMMAND_SIGNATURE_DESC sad{kSa, 3, sa, 0}, sbd{kSb, 3, sb, 0};
                ComPtr<ID3D12CommandSignature> sigA, sigB;
                r.device->CreateCommandSignature(&sad, root.Get(), IID_PPV_ARGS(&sigA));
                r.device->CreateCommandSignature(&sbd, root2.Get(), IID_PPV_ARGS(&sigB));
                ComPtr<ID3D12Resource> eiState;
                {
                    D3D12_RESOURCE_DESC eid = ibuf->GetDesc();
                    eid.Width = 512;
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &eid,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&eiState));
                    uint8_t* m8 = nullptr;
                    eiState->Map(0, nullptr, reinterpret_cast<void**>(&m8));
                    std::memset(m8, 0, 512);
                    const float ka[3][4] = {
                        {0.10f, 0.00f, 0.2f, 0.7f}, {-0.3f, 0.1f, 0.8f, 0.3f}, {0.2f, -0.2f, 0.5f, 0.5f}};
                    const D3D12_VERTEX_BUFFER_VIEW va[3] = {vbv, vbv2, vbv};
                    const D3D12_DRAW_ARGUMENTS dra{4, 2, 0, 0};
                    for (int c = 0; c < 3; ++c) {
                        std::memcpy(m8 + c * kSa, ka[c], 16);
                        std::memcpy(m8 + c * kSa + 16, &va[c], 16);
                        std::memcpy(m8 + c * kSa + 32, &dra, 16);
                    }
                    const float kb[2][2] = {{0.9f, 0.1f}, {0.3f, 0.6f}};
                    const D3D12_DRAW_INDEXED_ARGUMENTS dib{4, 2, 0, 0, 0};
                    for (int c = 0; c < 2; ++c) {
                        std::memcpy(m8 + kSbAt + c * kSb, kb[c], 8);
                        std::memcpy(m8 + kSbAt + c * kSb + 8, &ibv, 16);
                        std::memcpy(m8 + kSbAt + c * kSb + 24, &dib, 20);
                    }
                    const uint32_t two = 2;
                    std::memcpy(m8 + kCountAt, &two, 4);
                    eiState->Unmap(0, nullptr);
                }
                auto scratchBarrier = [&](ID3D12GraphicsCommandList* l) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {scratch.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                    D3D12_RESOURCE_STATE_GENERIC_READ};
                    l->ResourceBarrier(1, &b);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    l->ResourceBarrier(1, &b);
                };
                auto mixEi = [&](ID3D12GraphicsCommandList* l) {
                    begin(l, psoColour.Get());
                    consts(l, 0.1f, 0.1f, 0.3f, 0.6f);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->ExecuteIndirect(sigA.Get(), 3, eiState.Get(), 0, nullptr, 0);
                    l->IASetVertexBuffers(0, 1, &vbv);  // (set again; the constants not: 0, as the call left them)
                    l->DrawInstanced(4, 2, 0, 0);
                    l->SetPipelineState(psoBlend.Get());
                    const float bf[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                    l->OMSetBlendFactor(bf);
                    l->ExecuteIndirect(sigA.Get(), 3, eiState.Get(), 0, eiState.Get(), kCountAt);  // (2 of 3)
                    consts(l, 0.02f, 0.06f, 0.2f, 0.9f);
                    l->IASetVertexBuffers(0, 1, &vbv2);
                    l->DrawInstanced(4, 2, 0, 0);
                    l->SetPipelineState(psoColour.Get());
                    l->ExecuteIndirect(sigA.Get(), 2, eiState.Get(), kSa, nullptr, 0);
                    scratchBarrier(l);  // (the group drawn just after an ExecuteIndirect: its put-back as it left them)
                    l->IASetVertexBuffers(0, 1, &vbv);
                    l->DrawInstanced(4, 2, 0, 0);  // (a group opened here: its snapshot's constants 0)
                    l->SetGraphicsRootSignature(root2.Get());
                    l->SetPipelineState(psoTex.Get());
                    consts(l, 0.07f, 0.07f, 0.1f, 0.0f);
                    l->SetGraphicsRootDescriptorTable(1, srv0);
                    l->ExecuteIndirect(sigB.Get(), 2, eiState.Get(), kSbAt, nullptr, 0);
                    l->SetGraphicsRootDescriptorTable(1, srv1);
                    l->IASetIndexBuffer(&ibv);
                    l->DrawIndexedInstanced(4, 2, 0, 0, 0);  // (constants 2-3 still 0)
                    l->SetGraphicsRootSignature(root.Get());
                    l->SetPipelineState(psoBlend.Get());
                    consts(l, 0.03f, 0.09f, 0.95f, 0.05f);
                    l->DrawInstanced(4, 2, 0, 0);
                    end(l, true);
                };
                // (per draw, then grouped: the same bytes; every stereo ExecuteIndirect grouped)
                auto eiRound = [&](const char* name) {
                    const mv::FocusGroupCounts e0 = mv::focus_group_counts();
                    const Shot per = run(false, mixEi);
                    const mv::FocusGroupCounts e1 = mv::focus_group_counts();
                    const Shot grp = run(true, mixEi);
                    const mv::FocusGroupCounts e2 = mv::focus_group_counts();
                    const int eErr = errors(name);
                    const int efd = diff(per.focus, grp.focus), edd = diff(per.depthTex, grp.depthTex),
                              eed = diff(per.eyes, grp.eyes);
                    const uint64_t keptEi = (e2.kept[6] - e1.kept[6]) + (e2.kept[7] - e1.kept[7]);
                    const uint64_t eGroups = e2.groups - e1.groups, eDraws = e2.draws - e1.draws,
                                   eBinds = e2.binds - e1.binds, eBindsPer = e1.binds - e0.binds;
                    int px = 0;
                    for (size_t i = 0; i + 16 <= grp.focus.size(); i += 16) {
                        float f;
                        std::memcpy(&f, &grp.focus[i], 4);
                        px += f != -1.0f ? 1 : 0;
                    }
                    const bool ok = efd == 0 && edd == 0 && eed == 0 && !eErr && keptEi == 0 && eGroups == 2 &&
                                    eDraws == 10 && eBinds == 4 && px > 0;
                    std::printf(
                        "d3d12 multiview gate focus-group %s: focus_diff=%d depth_diff=%d eyes_diff=%d drawn_px=%d "
                        "groups=%llu draws=%llu binds=%llu (per draw %llu) kept_indirect=%llu errors=%d -> %s\n",
                        name, efd, edd, eed, px, static_cast<unsigned long long>(eGroups),
                        static_cast<unsigned long long>(eDraws), static_cast<unsigned long long>(eBinds),
                        static_cast<unsigned long long>(eBindsPer), static_cast<unsigned long long>(keptEi), eErr,
                        ok ? "PASS" : "CHECK (see the numbers)");
                    return std::make_pair(ok, per);
                };
                const auto [eiOk, eiPer] = eiRound("ei state");
                check(eiOk,
                      "focus groups: ExecuteIndirects setting constants, vertex and index buffers (several commands, a "
                      "count buffer, two root signatures) grouped exactly as per draw, two binds a group");
                // (a) The eyes by the focus-flag twin with its flag-0 constants (periphery texture detail on).
                const float mipWas = mv::periphery_mip_counts().levels;
                const bool mipOnWas = mv::periphery_mip_counts().on;
                mv::set_periphery_mip_twins(true);
                mv::set_periphery_mip(1.0f);
                const uint64_t eyeDraws0 = mv::periphery_mip_counts().eyeDraws;
                const auto [eiTwinOk, eiTwinPer] = eiRound("ei state eyes by the flag twin");
                const uint64_t eyeDrawsN = mv::periphery_mip_counts().eyeDraws - eyeDraws0;
                std::printf("     eyes drawn by the flag twin: %llu (20 expected: 10 a list, per draw and grouped)\n",
                            static_cast<unsigned long long>(eyeDrawsN));
                mv::set_periphery_mip_twins(mipOnWas);
                mv::set_periphery_mip(mipWas);
                check(eiTwinOk && eyeDrawsN == 20,
                      "focus groups: with the eyes by the flag twin (flag-0 constants), ExecuteIndirects setting state "
                      "grouped exactly as per draw");
                // Controls: what the ExecuteIndirect leaves not followed (the shadow keeps the game's constants); the
                // captured constants left out of the replay.
                mv::focus_group_test(1u << 29);
                const Shot noAfter = run(true, mixEi);
                mv::focus_group_test(1u << 30);
                const Shot eiNoConsts = run(true, mixEi);
                mv::focus_group_test(0);
                errors("focus groups: the ei controls");
                const int naf = diff(eiPer.focus, noAfter.focus) + diff(eiPer.eyes, noAfter.eyes),
                          ncf = diff(eiPer.focus, eiNoConsts.focus);
                std::printf(
                    "d3d12 multiview gate focus-group ei state control: the state an ExecuteIndirect leaves "
                    "not followed, focus+eyes diff=%d -> %s\n",
                    naf, naf > 0 ? "FAIL as it must" : "CHECK (it matched)");
                std::printf(
                    "d3d12 multiview gate focus-group ei state control: root constants not replayed, "
                    "focus_diff=%d -> %s\n",
                    ncf, ncf > 0 ? "FAIL as it must" : "CHECK (it matched)");
                check(naf > 0 && ncf > 0,
                      "focus groups: controls (an ExecuteIndirect's reset not followed, constants left out) differ");
