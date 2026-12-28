// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. focus_aa as ACE drives it on an offline fixture of ACE's frame: rooms, exposure, mark, depth, vectors and
// the box moving with the gaze.
                // ---- focus_aa as ACE drives it (the chain off): an offline fixture of ACE's frame, checked on PIXELS.
                // Each frame: S the stereo scene (colour and depth rooms), V a stereo velocity pass (a vectors room,
                // 0.5 x (current - previous) NDC by its pixel shader), M a later writer (the scene colour cleared,
                // both slices, after S), B and C as above, F the final pass with the mod's trigger (its told jitter,
                // its exposure: a 1x1 only a followed list ever moved) armed before its draw. The fake upscaler
                // passes its colour through, marks a 4x4 corner, and reads back what it was given. Asserted: the
                // focus image shows the mark (the AA reaches what the final pass reads), the colour it got is S's
                // (not M's clear), its vectors are the expected focus pixels for the known camera move (sign and
                // size), its jitter the told one x density, its exposure the test's value, both eyes every frame.
                {
                    mv::set_stages(mv::kStagePost | mv::kStageDlss, false);
                    mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                    std::string verr;
                    static const char kVelVs[] = R"(
cbuffer Pass : register(b1) { float4x4 view0, view1, proj0, proj1, plain0, plain1, prev0, prev1; };
cbuffer Obj : register(b2) { float4x4 model; };
struct VOut { float4 pos : SV_Position; float4 cur : SCREEN_POS; float4 old : SCREEN_POS_PREVIOUS;
              uint vp : SV_ViewportArrayIndex; };
VOut main(float3 p : POSITION, uint id : SV_InstanceID) {
    const bool right = (id & 1) != 0;
    const float4 w = mul(float4(p, 1), model);
    const float4 v = mul(w, right ? view1 : view0);
    VOut o;
    o.pos = mul(v, right ? proj1 : proj0);
    o.cur = mul(v, right ? plain1 : plain0);
    o.old = mul(w, right ? prev1 : prev0);
    o.vp = id & 1;
    return o;
})";
                    static const char kVelPs[] = R"(
float2 main(float4 pos : SV_Position, float4 cur : SCREEN_POS, float4 old : SCREEN_POS_PREVIOUS) : SV_Target {
    return 0.5 * (cur.xy / cur.w - old.xy / old.w);
})";
                    const auto vvs =
                        dxil::compile_hlsl(kVelVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    const auto vps =
                        dxil::compile_hlsl(kVelPs, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    D3D12_ROOT_PARAMETER vp2[2] = {};
                    vp2[0].ParameterType = vp2[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    vp2[0].Descriptor = {1, 0};
                    vp2[1].Descriptor = {2, 0};
                    const auto vBlob =
                        serialize({2, vp2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
                    ComPtr<ID3D12RootSignature> vRoot;
                    r.device->CreateRootSignature(0, vBlob.data(), vBlob.size(), IID_PPV_ARGS(&vRoot));
                    D3D12_INPUT_ELEMENT_DESC vl[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                                                      D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC vpd{};
                    vpd.pRootSignature = vRoot.Get();
                    vpd.VS = {vvs.data(), vvs.size()};
                    vpd.PS = {vps.data(), vps.size()};
                    vpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                    vpd.SampleMask = UINT_MAX;
                    vpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                    vpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                    vpd.InputLayout = {vl, 1};
                    vpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                    vpd.NumRenderTargets = 1;
                    vpd.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
                    vpd.SampleDesc.Count = 1;
                    const uint64_t twins0 = mv::count(mv::kTwinsMade);
                    ComPtr<ID3D12PipelineState> vPso;
                    r.device->CreateGraphicsPipelineState(&vpd, IID_PPV_ARGS(&vPso));
                    const auto vUntil = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    while (mv::count(mv::kTwinsMade) == twins0 && std::chrono::steady_clock::now() < vUntil)
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    // the vectors room (an atlas RG16F render target), its view; the constants (identity matrices,
                    // the previous frame's moved by t in NDC: the vectors -t/2 everywhere)
                    D3D12_RESOURCE_DESC vd2 = colour->GetDesc();
                    vd2.Format = DXGI_FORMAT_R16G16_FLOAT;
                    ComPtr<ID3D12Resource> velRoom, vConst, vQuad, expoIn, expoUp, mark, rb;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd2,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&velRoom));
                    ComPtr<ID3D12DescriptorHeap> vRtvHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC vrh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&vrh, IID_PPV_ARGS(&vRtvHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE velRtv = vRtvHeap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_RENDER_TARGET_VIEW_DESC vrv{};
                    vrv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    vrv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    r.device->CreateRenderTargetView(velRoom.Get(), &vrv, velRtv);
                    const float tMove[2] = {0.1f, -0.2f};
                    D3D12_RESOURCE_DESC cbd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                            0,
                                            1024,
                                            1,
                                            1,
                                            1,
                                            DXGI_FORMAT_UNKNOWN,
                                            {1, 0},
                                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                            D3D12_RESOURCE_FLAG_NONE};
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&vConst));
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vQuad));
                    {
                        float* c = nullptr;
                        vConst->Map(0, nullptr, reinterpret_cast<void**>(&c));
                        std::memset(c, 0, 1024);
                        for (int m = 0; m < 9; ++m)  // 8 Pass matrices, then (at 512) the model: identity
                            for (int k = 0; k < 4; ++k) c[(m == 8 ? 128 : m * 16) + k * 4 + k] = 1.0f;
                        for (int m = 6; m < 8; ++m) {  // prev0, prev1 (column-major: register k is column k)
                            c[m * 16 + 0 * 4 + 3] = tMove[0];
                            c[m * 16 + 1 * 4 + 3] = tMove[1];
                        }
                        vConst->Unmap(0, nullptr);
                        float* q = nullptr;
                        vQuad->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        const float quad[12] = {-1, -1, 0.5f, -1, 1, 0.5f, 1, -1, 0.5f, 1, 1, 0.5f};
                        std::memcpy(q, quad, sizeof(quad));
                        vQuad->Unmap(0, nullptr);
                    }
                    // the exposure: a 1x1 R32F the game's upscaler reads, 0.75, its state set by a followed list
                    D3D12_RESOURCE_DESC exd = colour->GetDesc();
                    exd.Width = exd.Height = 1;
                    exd.Format = DXGI_FORMAT_R32_FLOAT;
                    exd.Flags = D3D12_RESOURCE_FLAG_NONE;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &exd,
                                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                      IID_PPV_ARGS(&expoIn));
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&expoUp));
                    {
                        float* e = nullptr;
                        expoUp->Map(0, nullptr, reinterpret_cast<void**>(&e));
                        e[0] = 0.75f;
                        expoUp->Unmap(0, nullptr);
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {expoIn.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                        D3D12_RESOURCE_STATE_COPY_DEST};
                        r.list->ResourceBarrier(1, &b);
                        D3D12_TEXTURE_COPY_LOCATION to{expoIn.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            from{expoUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                        from.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 256};
                        r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    }
                    // the mark: 4x4 of 0.5 (where the scene is the clear's -1: black there without it)
                    D3D12_RESOURCE_DESC md = colour->GetDesc();
                    md.Width = md.Height = 4;
                    md.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                    {
                        const mv::OwnScope own;  // (ours: never a room)
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md,
                                                          D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                          IID_PPV_ARGS(&mark));
                    }
                    D3D12_RESOURCE_DESC rbd = cbd;
                    rbd.Width = 4096;
                    const D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
                    r.device->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&rb));
                    {  // (the mark's value: cleared through a view of ours)
                        ComPtr<ID3D12DescriptorHeap> mh;
                        const D3D12_DESCRIPTOR_HEAP_DESC mhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                        r.device->CreateDescriptorHeap(&mhd, IID_PPV_ARGS(&mh));
                        const mv::OwnScope own;
                        r.device->CreateRenderTargetView(mark.Get(), nullptr, mh->GetCPUDescriptorHandleForHeapStart());
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {mark.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET};
                        r.list->ResourceBarrier(1, &b);
                        const float half[4] = {0.5f, 0.5f, 0.5f, 1};
                        r.list->ClearRenderTargetView(mh->GetCPUDescriptorHandleForHeapStart(), half, 0, nullptr);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    }
                    struct Seen {
                        ID3D12Resource* mark = nullptr;
                        ID3D12Resource* rb = nullptr;
                        int calls = 0, withExposure = 0;
                        float jitter[2] = {}, density[2] = {};
                        uint32_t w = 0, h = 0;
                    } seen;
                    seen.mark = mark.Get();
                    seen.rb = rb.Get();
                    const auto fakeUp = [](void* context, const mv::FocusUpscale& u) -> bool {
                        auto* sn = static_cast<Seen*>(context);
                        ID3D12GraphicsCommandList* l = u.list;
                        if (!l || !u.output || !u.colour || !u.motion) return false;
                        ++sn->calls;
                        sn->jitter[0] = u.jitter[0], sn->jitter[1] = u.jitter[1];
                        sn->density[0] = u.density[0], sn->density[1] = u.density[1];
                        sn->w = u.width, sn->h = u.height;
                        const D3D12_RESOURCE_STATES in = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        ID3D12Resource* srcs[3] = {u.colour, u.motion, nullptr};
#ifdef SIMQVFR_MV12_FOCUS_AA_OURS
                        if (u.exposure) srcs[2] = u.exposure, ++sn->withExposure;
#endif
                        // what it was given, one texel each (the colour and vectors at 2,2; the exposure)
                        const DXGI_FORMAT fmts[3] = {u.colour->GetDesc().Format, u.motion->GetDesc().Format,
                                                     srcs[2] ? srcs[2]->GetDesc().Format : DXGI_FORMAT_UNKNOWN};
                        D3D12_RESOURCE_BARRIER b[4] = {};
                        UINT nb = 0;
                        for (int i = 0; i < 3; ++i)
                            if (srcs[i])
                                b[nb++].Transition = {srcs[i], 0,
                                                      i == 2 ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                             : in,
                                                      D3D12_RESOURCE_STATE_COPY_SOURCE};
                        b[nb++].Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_COPY_DEST};
                        l->ResourceBarrier(nb, b);
                        for (int i = 0; i < 3; ++i) {
                            if (!srcs[i]) continue;
                            D3D12_TEXTURE_COPY_LOCATION to{sn->rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                                from{srcs[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                            to.PlacedFootprint = {static_cast<UINT64>(i) * 1024, {fmts[i], 1, 1, 1, 256}};
                            const D3D12_BOX one{i == 2 ? 0u : 2u, i == 2 ? 0u : 2u, 0,
                                                i == 2 ? 1u : 3u, i == 2 ? 1u : 3u, 1};
                            l->CopyTextureRegion(&to, 0, 0, 0, &from, &one);
                        }
                        D3D12_TEXTURE_COPY_LOCATION out{u.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            col{u.colour, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            mk{sn->mark, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                        l->CopyTextureRegion(&out, 0, 0, 0, &col, nullptr);  // (passed through)
                        l->CopyTextureRegion(&out, 0, 0, 0, &mk, nullptr);   // (the corner marked)
                        for (UINT i = 0; i < nb; ++i)
                            std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
                        l->ResourceBarrier(nb, b);
                        return true;
                    };
                    mv::set_focus_upscaler(fakeUp, &seen);
                    const float told[2] = {0.25f, -0.125f};
                    ID3D12PipelineState* velPso = vPso.Get();
                    bool staticScene = false;             // (the velocity pass: zero but for a small object)
                    ComPtr<ID3D12Resource> quadSmall;     // (that object's quad)
                    std::function<void()> afterVelocity;  // (the packing pass, when run)
                    auto velocityPass = [&]() {
                        begin(velPso);
                        r.list->OMSetRenderTargets(1, &velRtv, FALSE, nullptr);
                        D3D12_VIEWPORT v2[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                                {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                        D3D12_RECT s2[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                        r.list->RSSetViewports(2, v2);
                        r.list->RSSetScissorRects(2, s2);
                        r.list->SetGraphicsRootSignature(vRoot.Get());
                        r.list->SetGraphicsRootConstantBufferView(0, vConst->GetGPUVirtualAddress());
                        r.list->SetGraphicsRootConstantBufferView(1, vConst->GetGPUVirtualAddress() + 512);
                        if (staticScene) {  // (no motion written for static geometry: zero there)
                            const float none[4] = {};
                            r.list->ClearRenderTargetView(velRtv, none, 0, nullptr);
                        }
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                        const D3D12_VERTEX_BUFFER_VIEW qv{(staticScene ? quadSmall : vQuad)->GetGPUVirtualAddress(), 48,
                                                          12};
                        r.list->IASetVertexBuffers(0, 1, &qv);
                        r.list->DrawInstanced(4, 2, 0, 0);
                        run();
                    };
                    auto laterWriter = [&]() {  // M: the scene colour cleared after S (both slices: the core's)
                        begin(nullptr);
                        const float seven[4] = {7, 7, 7, 7};
                        r.list->ClearRenderTargetView(rtv, seven, 0, nullptr);
                        run();
                    };
                    // the depth the trigger names: the scene's depth target, or (ACE's case) a hi-Z room a single pass
                    // makes from it (here a clear: no stereo pass ever draws it)
                    ID3D12Resource* armDepth = depth.Get();
                    D3D12_RESOURCE_DESC hzd = colour->GetDesc();
                    hzd.Format = DXGI_FORMAT_R32_FLOAT;
                    hzd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    ComPtr<ID3D12Resource> hiZ;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &hzd,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&hiZ));
                    ComPtr<ID3D12DescriptorHeap> hzHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC hzh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&hzh, IID_PPV_ARGS(&hzHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE hzRtv = hzHeap->GetCPUDescriptorHandleForHeapStart();
                    r.device->CreateRenderTargetView(hiZ.Get(), nullptr, hzRtv);
                    bool hiZPass = false, slice0Writer = false;
                    UINT finalTable = 600;     // (C, the veil, the exposure; the read-only variants swap the veil)
                    auto finalArmed = [&]() {  // F: the final pass, the mod's trigger armed before its draw
                        begin(tonemapPso.Get());
                        D3D12_RESOURCE_BARRIER b3[3] = {};
                        b3[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(3, b3);
                        for (int e = 0; e < 2; ++e) {
                            mv::FocusAaInputs in;
                            in.list = r.list.Get();
                            in.eye = e;
                            in.colour = colour.Get();
                            in.depth = armDepth;
                            in.motion = velRoom.Get();
                            in.gameOutput = colour.Get();
                            in.jitter[0] = told[0], in.jitter[1] = told[1];
#ifdef SIMQVFR_MV12_FOCUS_AA_OURS
                            in.exposure = expoIn.Get();
#endif
                            mv::focus_aa_arm(in);
                        }
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(finalTable));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(3, b3);
                        run();
                    };
                    auto frameAce = [&](bool m) {
                        record(true);
                        velocityPass();
                        if (afterVelocity) afterVelocity();
                        if (hiZPass) {  // (made by a single pass after the scene: its slice 1 never drawn)
                            begin(nullptr);
                            const float far0[4] = {0, 0, 0, 0};
                            r.list->ClearRenderTargetView(hzRtv, far0, 0, nullptr);
                            run();
                        }
                        if (slice0Writer) {  // M, slice 0 only: a copy into the scene colour from outside the rooms
                            begin(nullptr);
                            D3D12_RESOURCE_BARRIER w{};
                            w.Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_COPY_DEST};
                            r.list->ResourceBarrier(1, &w);
                            D3D12_TEXTURE_COPY_LOCATION to{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                                from{mark.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                            r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                            std::swap(w.Transition.StateBefore, w.Transition.StateAfter);
                            r.list->ResourceBarrier(1, &w);
                            run();
                        }
                        if (m) laterWriter();
                        keptB(100);
                        unseenC();
                        finalArmed();
                        mv::frame_from(g, 1.0, 0);
                    };
                    auto focusImg = [&]() {
                        ID3D12Resource* img = nullptr;
                        if (!mv::debug_image(img, fillState) || !img || img->GetDesc().Width != areaW)
                            return std::vector<uint8_t>{};
                        return bytes8(img, fillState, areaW, areaH, img->GetDesc().Format);
                    };
                    auto readRb = [&](float (&colourTexel)[4], float (&mvTexel)[2], float& expoTexel) {
                        uint8_t* q = nullptr;
                        rb->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        std::memcpy(colourTexel, q, 16);
                        const uint16_t* h16 = reinterpret_cast<const uint16_t*>(q + 1024);
                        auto half = [](uint16_t hv) {
                            const uint32_t sgn = (hv >> 15) & 1, ex = (hv >> 10) & 31, man = hv & 1023;
                            const float v = ex == 0
                                                ? std::ldexp(static_cast<float>(man), -24)
                                                : std::ldexp(static_cast<float>(man | 1024), static_cast<int>(ex) - 25);
                            return sgn ? -v : v;
                        };
                        mvTexel[0] = half(h16[0]), mvTexel[1] = half(h16[1]);
                        std::memcpy(&expoTexel, q + 2048, 4);
                        rb->Unmap(0, nullptr);
                    };
                    // the plain image (no AA yet: the first frame learns which rooms are the inputs)
                    frameAce(true);
                    const std::vector<uint8_t> plainImg = focusImg();
                    uint64_t v0f = 0, d0f = 0, v1f = 0, d1f = 0;
                    int framesOk = 0, markBad = 0, restBad = 0, colourBad = 0, mvBad = 0, jitterBad = 0, expoBad = 0;
                    float lastMv[2] = {}, lastColour[4] = {}, lastExpo = 0, wantMv[2] = {};
                    const int kFixtureFrames = 20;
                    uint64_t fl0 = 0, ff0 = 0, fx0 = 0, fl1 = 0, ff1 = 0, fx1 = 0;
                    mv::deferred_counts(fl0, ff0, fx0);
                    const uint64_t finals0 = mv::final_passes();
                    for (int fr = 0; fr < kFixtureFrames; ++fr) {
                        mv::deferred_views(v0f, d0f);
                        const int calls0 = seen.calls;
                        frameAce(true);
                        mv::deferred_views(v1f, d1f);
                        const std::vector<uint8_t> fimg = focusImg();
                        float ct[4] = {}, mt[2] = {}, et = 0;
                        readRb(ct, mt, et);
                        // marked corner: 4x4 at each eye's focus view origin changed (red); the rest as the plain image
                        int mb = fimg.empty() ? 1 : 0, rest = fimg.empty() || plainImg.empty() ? 1 : 0;
                        for (UINT y = 0; y < areaH && !fimg.empty() && !plainImg.empty(); ++y)
                            for (UINT x = 0; x < areaW; ++x) {
                                const UINT lx = x % (areaW / 2);
                                const bool corner = lx < 4 && y < 4;
                                for (int c = 0; c < 3; ++c) {
                                    const int got = fimg[y * 512 + x * 4 + c], was = plainImg[y * 512 + x * 4 + c];
                                    if (corner)
                                        mb += c == 0 && std::abs(got - was) <= 2 ? 1 : 0;
                                    else
                                        rest += std::abs(got - was) > 2 ? 1 : 0;
                                }
                            }
                        // the expected vectors: v = 0.5 x (current - previous) = -t/2 NDC; towards the previous
                        // frame in eye pixels (-v.x x eye width, +v.y x eye height), x density
                        wantMv[0] = (tMove[0] / 2) * kEye * seen.density[0];
                        wantMv[1] = (-tMove[1] / 2) * kEye * seen.density[1];
                        const bool mvOk = std::fabs(mt[0] - wantMv[0]) < 0.02f * std::fabs(wantMv[0]) + 0.01f &&
                                          std::fabs(mt[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                        const bool jitOk = std::fabs(seen.jitter[0] - told[0] * seen.density[0]) < 1e-4f &&
                                           std::fabs(seen.jitter[1] - told[1] * seen.density[1]) < 1e-4f;
                        const bool colOk = ct[0] != 7.0f;  // (S's scene, not M's clear)
                        const bool expoOk = et == 0.75f;
                        markBad += mb ? 1 : 0;
                        restBad += rest ? 1 : 0;
                        colourBad += colOk ? 0 : 1;
                        mvBad += mvOk ? 0 : 1;
                        jitterBad += jitOk ? 0 : 1;
                        expoBad += expoOk ? 0 : 1;
                        framesOk += v1f == v0f + 2 && d1f == d0f && seen.calls == calls0 + 2 && !mb && !rest && colOk &&
                                            mvOk && jitOk && expoOk
                                        ? 1
                                        : 0;
                        if (fr == kFixtureFrames - 1 && !fimg.empty() && !plainImg.empty())
                            std::printf(
                                "  (ace fixture: corner 0,0 got %d,%d,%d plain %d,%d,%d; 1,1 got %d plain %d)\n",
                                fimg[0], fimg[1], fimg[2], plainImg[0], plainImg[1], plainImg[2], fimg[512 + 4],
                                plainImg[512 + 4]);
                        std::memcpy(lastMv, mt, sizeof(mt));
                        std::memcpy(lastColour, ct, sizeof(ct));
                        lastExpo = et;
                    }
                    // ACE's ground: static geometry writes no motion (its velocity room 0 there; only a small object
                    // drawn), and a packing pass (a dispatch per eye, its constant buffer the inverse, current and
                    // previous projections and the eye's pixel offset) makes the camera motion from depth. The focus
                    // views' vectors at a static texel must be the camera move (the core's own camera motion, from
                    // the packing pass's rows of this frame).
                    static const char kPackCs[] = R"(
cbuffer Pack : register(b0) {
    column_major float4x4 inverseViewProj; column_major float4x4 viewProj; column_major float4x4 prevViewProj;
    float2 rcpRes; float2 jitter; int4 indices; float4 misc; float2 pixelOffset; float2 pad;
};
Texture2D<float> depthT : register(t0);
Texture2D<float2> velT : register(t1);
RWTexture2D<float2> outT : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 px = uint2(pixelOffset + float2(id.xy));
    const float d = depthT.Load(int3(px, 0));
    const float2 v = velT.Load(int3(px, 0));
    float2 o = 0;
    if (v.x == 0 && v.y == 0) {
        const float2 uv = (float2(id.xy) + 0.5) * rcpRes;
        const float4 ndc = float4(uv.x * 2 - 1, -(uv.y * 2 - 1), d, 1);
        const float4 p = mul(inverseViewProj, ndc);
        const float4 w = float4(p.xyz / p.w, 1);
        const float4 c = mul(viewProj, w), q = mul(prevViewProj, w);
        o = (c.xy / c.w - q.xy / q.w) * float2(0.5, -0.5);
    }
    const float2 own = float2(v.x, -v.y);
    outT[px] = (v.x != 0 || v.y != 0 ? own : o) * misc.z;
})";
                    const auto packCs =
                        dxil::compile_hlsl(kPackCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    D3D12_DESCRIPTOR_RANGE pr[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
                                                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
                    D3D12_ROOT_PARAMETER pp3[3] = {};
                    pp3[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    pp3[0].Descriptor = {0, 0};
                    pp3[1].ParameterType = pp3[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                    pp3[1].DescriptorTable = {1, &pr[0]};
                    pp3[2].DescriptorTable = {1, &pr[1]};
                    const auto pBlob = serialize({3, pp3, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                    ComPtr<ID3D12RootSignature> packRoot;
                    r.device->CreateRootSignature(0, pBlob.data(), pBlob.size(), IID_PPV_ARGS(&packRoot));
                    uint32_t pc0 = 0, pf0 = 0, pc1 = 0, pf1 = 0;
#ifdef SIMQVFR_MV12_CAMERA_MOTION
                    mv::camera_motion_counts(pc0, pf0);
#endif
                    D3D12_COMPUTE_PIPELINE_STATE_DESC pkd{};
                    pkd.pRootSignature = packRoot.Get();
                    pkd.CS = {packCs.data(), packCs.size()};
                    ComPtr<ID3D12PipelineState> packPso;
                    r.device->CreateComputePipelineState(&pkd, IID_PPV_ARGS(&packPso));
                    const auto pUntil = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    do {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
#ifdef SIMQVFR_MV12_CAMERA_MOTION
                        mv::camera_motion_counts(pc1, pf1);
#endif
                    } while (pf1 == pf0 && std::chrono::steady_clock::now() < pUntil);
                    // its constant buffers (identity inverse and current, the previous moved by t: camera motion
                    // -t/2 in the vectors' convention), its output (not a room: UAV only), its views
                    ComPtr<ID3D12Resource> packCb, packOut;
                    D3D12_RESOURCE_DESC pcb = cbd;
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &pcb,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&packCb));
                    {
                        float* c = nullptr;
                        packCb->Map(0, nullptr, reinterpret_cast<void**>(&c));
                        std::memset(c, 0, 1024);
                        for (int eye = 0; eye < 2; ++eye) {
                            float* e = c + eye * 128;  // (512 bytes apart: two buffers)
                            for (int m = 0; m < 3; ++m)
                                for (int k = 0; k < 4; ++k) e[m * 16 + k * 4 + k] = 1.0f;
                            e[32 + 12] = tMove[0];  // prevViewProj's column 3: the translation
                            e[32 + 13] = tMove[1];
                            e[48] = 1.0f / kEye, e[49] = 1.0f / kEye;  // rcpRes
                            e[58] = -1.0f;                             // misc.z: the sign
                            e[60] = eye ? float(kEye) : 0.0f;          // pixelOffset
                        }
                        packCb->Unmap(0, nullptr);
                    }
                    D3D12_RESOURCE_DESC pod = vd2;
                    pod.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pod,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      IID_PPV_ARGS(&packOut));
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&quadSmall));
                    {
                        float* q = nullptr;
                        quadSmall->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        const float quad[12] = {0.6f, 0.6f, 0.5f, 0.6f, 1, 0.5f, 1, 0.6f, 0.5f, 1, 1, 0.5f};
                        std::memcpy(q, quad, sizeof(quad));
                        quadSmall->Unmap(0, nullptr);
                    }
                    D3D12_SHADER_RESOURCE_VIEW_DESC vsv{};
                    vsv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    vsv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    vsv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    vsv.Texture2D.MipLevels = 1;
                    r.device->CreateShaderResourceView(velRoom.Get(), &vsv, cpuAt(big.Get(), 1300));
                    r.device->CreateShaderResourceView(velRoom.Get(), &vsv, cpuAt(big.Get(), 1301));
                    D3D12_UNORDERED_ACCESS_VIEW_DESC puv{};
                    puv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    puv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    r.device->CreateUnorderedAccessView(packOut.Get(), nullptr, &puv, cpuAt(big.Get(), 1302));
                    auto packingPass = [&]() {  // the game's packing pass: a dispatch per eye
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {velRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->SetPipelineState(packPso.Get());
                        r.list->SetComputeRootSignature(packRoot.Get());
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(1300));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(1302));
                        for (int eye = 0; eye < 2; ++eye) {
                            r.list->SetComputeRootConstantBufferView(0, packCb->GetGPUVirtualAddress() + eye * 512);
                            r.list->Dispatch(kEye / 8, kEye / 8, 1);
                        }
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    staticScene = true;
                    afterVelocity = packingPass;
                    float camMv[2] = {};
                    int camFrames = 0;
                    frameAce(true);  // (the rooms learned)
                    for (int fr = 0; fr < 4; ++fr) {
                        uint64_t ca0 = 0, cb0 = 0, ca1 = 0, cb1 = 0;
                        mv::deferred_views(ca0, cb0);
                        frameAce(true);
                        mv::deferred_views(ca1, cb1);
                        float ct[4] = {}, et = 0;
                        readRb(ct, camMv, et);
                        const bool mvOk = std::fabs(camMv[0] - wantMv[0]) < 0.02f * std::fabs(wantMv[0]) + 0.01f &&
                                          std::fabs(camMv[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                        camFrames += ca1 == ca0 + 2 && cb1 == cb0 && mvOk ? 1 : 0;
                    }
                    staticScene = false;  // (the packing pass stays: once found, a frame without it gets no AA)
                    const bool camOk = camFrames == 4 && pf1 > pf0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture camera motion: static geometry writes no "
                        "motion, the packing pass found=%d, a static texel's vectors %.3f,%.3f (want %.3f,%.3f), "
                        "frames ok %d of 4 -> %s\n",
                        pf1 > pf0 ? 1 : 0, camMv[0], camMv[1], wantMv[0], wantMv[1], camFrames,
                        camOk ? "PASS" : "CHECK");
                    // The box moving with the gaze: each frame both boxes 1/16 NDC right. A static texel's vectors gain
                    // the box's move (its origin's move in eye pixels x density), from the frame the move is drawn in.
                    float boxMv[2] = {};
                    const float boxStep = 0.0625f;
                    for (int fr = 0; fr < 3; ++fr) {
                        g.centre[0][0] += boxStep;
                        g.centre[1][0] += boxStep;
                        frameAce(true);
                        float ct[4] = {}, et = 0;
                        readRb(ct, boxMv, et);
                    }
                    const float boxWant = wantMv[0] + boxStep * 0.5f * kEye * seen.density[0];
                    const bool boxOk = std::fabs(boxMv[0] - boxWant) < 0.02f * std::fabs(boxWant) + 0.01f &&
                                       std::fabs(boxMv[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture box move: the boxes %.4f NDC right each frame: "
                        "vectors %.3f,%.3f (want %.3f,%.3f: the camera move plus the box's) -> %s\n",
                        boxStep, boxMv[0], boxMv[1], boxWant, wantMv[1], boxOk ? "PASS" : "CHECK");
                    g.centre[0][0] -= 3 * boxStep;
                    g.centre[1][0] -= 3 * boxStep;
                    frameAce(true);
                    frameAce(true);
                    // ACE's case: the trigger names a hi-Z room made from the scene depth by a single pass; and a
                    // slice-0-only writer after S: the depth is the scene's depth target's, both eyes done, the image
                    // marked as before.
                    auto variant = [&](bool hz, bool s0) {
                        hiZPass = hz, slice0Writer = s0;
                        armDepth = hz ? hiZ.Get() : depth.Get();
                        int ok = 0;
                        frameAce(true);  // (the trigger's rooms learned)
                        for (int fr = 0; fr < 4; ++fr) {
                            uint64_t a0 = 0, b0 = 0, a1 = 0, b1 = 0;
                            mv::deferred_views(a0, b0);
                            frameAce(true);
                            mv::deferred_views(a1, b1);
                            const std::vector<uint8_t> vimg = focusImg();
                            bool marked = !vimg.empty() && !plainImg.empty();
                            for (UINT y = 0; y < 4 && marked; ++y)
                                for (UINT x = 0; x < 4; ++x)
                                    marked = marked &&
                                             std::abs(int(vimg[y * 512 + x * 4]) - int(plainImg[y * 512 + x * 4])) > 2;
                            float ct[4] = {}, mt[2] = {}, et = 0;
                            readRb(ct, mt, et);
                            ok += a1 == a0 + 2 && b1 == b0 && marked && ct[0] != 7.0f && ct[0] != 0.5f ? 1 : 0;
                        }
                        hiZPass = slice0Writer = false;
                        armDepth = depth.Get();
                        return ok;
                    };
                    const int hzOk = variant(true, false), s0Ok = variant(false, true);
                    const bool variantsOk = hzOk == 4 && s0Ok == 4;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture variants: the trigger's depth a hi-Z room made "
                        "by a single pass, frames ok %d of 4; a slice-0-only writer after the scene, frames ok "
                        "%d of 4 -> %s\n",
                        hzOk, s0Ok, variantsOk ? "PASS" : "CHECK");
                    // The sign pinned by structure: a vectors shader writing previous - current (the minuend the previous
                    // position) gives the same focus vectors. Control (computed): the vectors at ACE's told scale (1 x
                    // density, what the core used before) are wrong in size and x sign.
                    static const char kVelPsFlipped[] = R"(
float2 main(float4 pos : SV_Position, float4 cur : SCREEN_POS, float4 old : SCREEN_POS_PREVIOUS) : SV_Target {
    return 0.5 * (old.xy / old.w - cur.xy / cur.w);
})";
                    const auto vps2 = dxil::compile_hlsl(kVelPsFlipped,
                                                         {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC vpd2 = vpd;
                    vpd2.PS = {vps2.data(), vps2.size()};
                    const uint64_t twins1 = mv::count(mv::kTwinsMade);
                    ComPtr<ID3D12PipelineState> vPso2;
                    r.device->CreateGraphicsPipelineState(&vpd2, IID_PPV_ARGS(&vPso2));
                    const auto vUntil2 = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    while (mv::count(mv::kTwinsMade) == twins1 && std::chrono::steady_clock::now() < vUntil2)
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    {  // (the previous - current shader's room content is +t/2: its prev matrices are the same)
                        float* c = nullptr;
                        vConst->Map(0, nullptr, reinterpret_cast<void**>(&c));
                        for (int m = 6; m < 8; ++m) {
                            c[m * 16 + 0 * 4 + 3] = tMove[0];
                            c[m * 16 + 1 * 4 + 3] = tMove[1];
                        }
                        vConst->Unmap(0, nullptr);
                    }
                    velPso = vPso2.Get();
                    float flipMv[2] = {};
                    for (int fr = 0; fr < 3; ++fr) {
                        frameAce(true);
                        float ct[4] = {}, et = 0;
                        readRb(ct, flipMv, et);
                    }
                    velPso = vPso.Get();
                    const bool flipOk = std::fabs(flipMv[0] - wantMv[0]) < 0.02f * std::fabs(wantMv[0]) + 0.01f &&
                                        std::fabs(flipMv[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture vectors sign: a shader writing previous - "
                        "current: %.3f,%.3f (want %.3f,%.3f) -> %s\n",
                        flipMv[0], flipMv[1], wantMv[0], wantMv[1], flipOk ? "PASS" : "CHECK");
                    const float oldRule[2] = {(-tMove[0] / 2) * seen.density[0], (-tMove[1] / 2) * seen.density[1]};
                    const bool oldWrong = std::fabs(oldRule[0] - wantMv[0]) > 1.0f;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture vectors control (computed): the raw values x "
                        "ACE's told scale 1 x density give %.3f,%.3f (want %.3f,%.3f) -> %s\n",
                        oldRule[0], oldRule[1], wantMv[0], wantMv[1],
                        oldWrong ? "FAIL as it must" : "CHECK (can't tell)");
