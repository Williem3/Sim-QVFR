// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. The post chain (F1b stage 1): its shaders, root signatures, textures and heaps, the game's post list and the
// doubled dispatch and draw checks.
    // ---- F1b stage 1 (post): a full-screen post draw and a compute pass made again on slice 1 ----
    // The game's post as ACE's: a full-screen draw reads the scene colour (a room texture), a half-size veil and a 1x1
    // exposure through a small table (the room and exposure views copied from a CPU heap, the veil's made in the
    // shader-visible heap) into a room target; a compute pass reads that and writes a room UAV texture over the atlas
    // (8x8 threads). Slice 1 must hold the same passes over the focus views: the scene's focus views, the veil at the
    // eye's place each focus pixel shows, the compute pass cut to the focus views' area. Control: the stage off.
    {
        constexpr char kPostVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
})";
        constexpr char kPostPs[] = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> V : register(t1);
Texture2D<float4> E : register(t2);
SamplerState lin : register(s0);
float4 main(float4 pos : SV_Position) : SV_Target {
    float4 a = A.Load(int3(pos.xy, 0));
    float4 v = V.SampleLevel(lin, pos.xy / float2(128, 64), 0);
    return float4(a.xy, v.x, v.y + E.Load(int3(0, 0, 0)).x);
})";
        constexpr char kPostCs[] = R"(
Texture2D<float4> B : register(t0);
RWTexture2D<float4> C : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { C[p] = B[p] * 0.001; })";
        constexpr char kFinalCs[] = R"(
Texture2D<float4> B : register(t0);
RWTexture2D<float4> D : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { D[p] = B[p]; })";
        constexpr char kHistCs[] = R"(
Texture2D<float4> B : register(t0);
RWTexture2D<float4> C : register(u0);
RWByteAddressBuffer H : register(u1);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { C[p] = 7; H.Store(0, 1); })";
        mv::set_stages(mv::kStagePost, true);
        const auto pvs = dxil::compile_hlsl(kPostVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
        const auto pps = dxil::compile_hlsl(kPostPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        const auto pcs = dxil::compile_hlsl(kPostCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        const auto hcs = dxil::compile_hlsl(kHistCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        const auto fcs = dxil::compile_hlsl(kFinalCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        uint32_t nt[3] = {};
        const bool psv = mv::psv_numthreads(pcs.data(), pcs.size(), nt) && nt[0] == 8 && nt[1] == 8 && nt[2] == 1;
        const bool psvNotCs = !mv::psv_numthreads(pps.data(), pps.size(), nt);
        check(psv && psvNotCs, "post: a compute shader's numthreads read from its PSV0 (a pixel shader's refused)");
        constexpr char kUavPs[] = R"(
RWByteAddressBuffer H : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target { H.Store(0, 1); return float4(pos.xy, 0.0, 1.0); })";
        const auto ups = dxil::compile_hlsl(kUavPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        check(mv::psv_declares_uav(ups.data(), ups.size()) == 1 && mv::psv_declares_uav(pps.data(), pps.size()) == 0 &&
                  mv::psv_declares_uav(hcs.data(), hcs.size()) == 1 && mv::psv_declares_uav(nullptr, 0) == -1,
              "per eye: a shader's UAVs read from its PSV0 (a pixel shader writing one, the post's reading only)");
        // Root signatures: the draw's table (3 SRVs) and a static sampler; the dispatches' (SRV, UAV[, UAV]).
        D3D12_DESCRIPTOR_RANGE gr{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
        D3D12_ROOT_PARAMETER gp{};
        gp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        gp.DescriptorTable = {1, &gr};
        D3D12_STATIC_SAMPLER_DESC smp{};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        const auto gBlob = serialize({1, &gp, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        D3D12_DESCRIPTOR_RANGE cr[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER cp{};
        cp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cp.DescriptorTable = {2, cr};
        const auto cBlob = serialize({1, &cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        cr[1].NumDescriptors = 2;
        const auto hBlob = serialize({1, &cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> gRoot, cRoot, hRoot;
        r.device->CreateRootSignature(0, gBlob.data(), gBlob.size(), IID_PPV_ARGS(&gRoot));
        r.device->CreateRootSignature(0, cBlob.data(), cBlob.size(), IID_PPV_ARGS(&cRoot));
        r.device->CreateRootSignature(0, hBlob.data(), hBlob.size(), IID_PPV_ARGS(&hRoot));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC fp{};
        fp.pRootSignature = gRoot.Get();
        fp.VS = {pvs.data(), pvs.size()};
        fp.PS = {pps.data(), pps.size()};
        fp.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        fp.SampleMask = UINT_MAX;
        fp.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        fp.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        fp.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        fp.NumRenderTargets = 1;
        fp.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        fp.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> postPso, csPso2, histPso, finalPso;
        r.device->CreateGraphicsPipelineState(&fp, IID_PPV_ARGS(&postPso));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = cRoot.Get();
        cpd.CS = {pcs.data(), pcs.size()};
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso2));
        cpd.CS = {fcs.data(), fcs.size()};
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&finalPso));
        cpd.CS = {hcs.data(), hcs.size()};
        cpd.pRootSignature = hRoot.Get();
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&histPso));
        // The textures: B (room, target), C (room, target + UAV), the veil (64x32), the exposure (1x1), a buffer.
        D3D12_RESOURCE_DESC rd2 = colour->GetDesc();
        ComPtr<ID3D12Resource> bTex, cTex, dTex, veilTex, expo, hist, up2;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&bTex));
        rd2.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&cTex));
        rd2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // (the game's final output: a display format)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&dTex));
        D3D12_RESOURCE_DESC vd = colour->GetDesc();
        vd.Width = kAtlasW / 2;
        vd.Height = kEye / 2;
        vd.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&veilTex));
        vd.Width = vd.Height = 1;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&expo));
        D3D12_RESOURCE_DESC hb = bd;
        hb.Width = 256;
        hb.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &hb, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&hist));
        const UINT vw = kAtlasW / 2, vh = kEye / 2, vpitch = vw * 16;  // (1024: 256-aligned)
        hb = bd;
        hb.Width = vpitch * vh + 512;
        hb.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &hb, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&up2));
        {
            float* q = nullptr;
            up2->Map(0, nullptr, reinterpret_cast<void**>(&q));
            for (UINT y = 0; y < vh; ++y)
                for (UINT x = 0; x < vw; ++x) {
                    float* px = q + (y * vpitch) / 4 + x * 4;
                    px[0] = (x + 0.5f) / vw;  // the veil's own UV: a bilinear sample of it is its coordinate
                    px[1] = (y + 0.5f) / vh;
                    px[2] = px[3] = 0;
                }
            float* e = q + (vpitch * vh) / 4;
            e[0] = 0.25f;
            e[1] = e[2] = e[3] = 0;
            up2->Unmap(0, nullptr);
        }
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION vdst{veilTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            vsrc{up2.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        vsrc.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, vw, vh, 1, vpitch};
        r.list->CopyTextureRegion(&vdst, 0, 0, 0, &vsrc, nullptr);
        D3D12_TEXTURE_COPY_LOCATION edst{expo.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            esrc{up2.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        esrc.PlacedFootprint = {vpitch * vh, {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, 256}};
        r.list->CopyTextureRegion(&edst, 0, 0, 0, &esrc, nullptr);
        r.list->Close();
        {
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        // The heaps: the game's main shader-visible one (65536 or more: made with our tail), a CPU staging one.
        ComPtr<ID3D12DescriptorHeap> big, stage, postRtv;
        D3D12_DESCRIPTOR_HEAP_DESC bigDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 70000,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&big));
        D3D12_DESCRIPTOR_HEAP_DESC stageDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16};
        r.device->CreateDescriptorHeap(&stageDesc, IID_PPV_ARGS(&stage));
        D3D12_DESCRIPTOR_HEAP_DESC rd3{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
        r.device->CreateDescriptorHeap(&rd3, IID_PPV_ARGS(&postRtv));
        // Grown with our tail, its GetDesc still the game's size.
        const bool tail = big && big->GetDesc().NumDescriptors == 70000 && mv::heap_tail(big.Get()) > 0;
        const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpuAt = [&](ID3D12DescriptorHeap* h, UINT i) {
            D3D12_CPU_DESCRIPTOR_HANDLE c = h->GetCPUDescriptorHandleForHeapStart();
            c.ptr += static_cast<SIZE_T>(i) * inc;
            return c;
        };
        auto gpuAt = [&](UINT i) {
            D3D12_GPU_DESCRIPTOR_HANDLE g2 = big->GetGPUDescriptorHandleForHeapStart();
            g2.ptr += static_cast<UINT64>(i) * inc;
            return g2;
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC sv2{};
        sv2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv2.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv2.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv2.Texture2D.MipLevels = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv2{};
        uv2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        uv2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_UNORDERED_ACCESS_VIEW_DESC hv{};
        hv.Format = DXGI_FORMAT_R32_TYPELESS;
        hv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        hv.Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
        r.device->CreateShaderResourceView(colour.Get(), &sv2, cpuAt(stage.Get(), 0));  // scene colour: copied
        r.device->CreateShaderResourceView(expo.Get(), &sv2, cpuAt(stage.Get(), 2));    // exposure: copied
        r.device->CreateShaderResourceView(bTex.Get(), &sv2, cpuAt(stage.Get(), 3));
        r.device->CreateUnorderedAccessView(cTex.Get(), nullptr, &uv2, cpuAt(stage.Get(), 4));
        r.device->CreateUnorderedAccessView(hist.Get(), nullptr, &hv, cpuAt(stage.Get(), 5));
        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 100), cpuAt(stage.Get(), 0),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 101));  // the veil: in the heap itself
        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CopyDescriptorsSimple(2, cpuAt(big.Get(), 200), cpuAt(stage.Get(), 3),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CopyDescriptorsSimple(3, cpuAt(big.Get(), 300), cpuAt(stage.Get(), 3),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CreateShaderResourceView(cTex.Get(), &sv2, cpuAt(stage.Get(), 7));
        D3D12_UNORDERED_ACCESS_VIEW_DESC dv2 = uv2;
        dv2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        r.device->CreateUnorderedAccessView(dTex.Get(), nullptr, &dv2, cpuAt(stage.Get(), 8));
        r.device->CopyDescriptorsSimple(2, cpuAt(big.Get(), 500), cpuAt(stage.Get(), 7),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CreateRenderTargetView(bTex.Get(), &rv, cpuAt(postRtv.Get(), 0));
        D3D12_CPU_DESCRIPTOR_HANDLE bRtv = postRtv->GetCPUDescriptorHandleForHeapStart(), cRtv = bRtv;
        cRtv.ptr += r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        r.device->CreateRenderTargetView(cTex.Get(), &rv, cRtv);
        std::printf("d3d12 multiview gate F1b heap: get_desc=%u tail=%u -> %s\n",
                    big ? big->GetDesc().NumDescriptors : 0, big ? mv::heap_tail(big.Get()) : 0,
                    tail ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf("d3d12 multiview gate F1b heap control: a CPU heap of 16 (below 65536) grown=%u -> %s\n",
                    mv::heap_tail(stage.Get()), mv::heap_tail(stage.Get()) ? "CHECK (grown)" : "FAIL as it must");
        check(tail && errors("post setup") == 0,
              "post: the game's main shader-visible heap made with our tail, its GetDesc the game's 70000; views "
              "recorded; no debug layer error");

        // The game's post list: B and C cleared, the full-screen draw over `vp`, the compute pass (or the histogram
        // one) over the atlas.
        auto postRecord = [&](const D3D12_VIEWPORT& vp, bool histogram, bool final = false) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), postPso.Get());
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            D3D12_RESOURCE_BARRIER b3[3] = {};
            b3[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(3, b3);
            const float clearB[4] = {-2, -2, -2, -2}, clearC[4] = {-3, -3, -3, -3};
            r.list->ClearRenderTargetView(cRtv, clearC, 0, nullptr);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            const D3D12_RECT sc{static_cast<LONG>(vp.TopLeftX), 0, static_cast<LONG>(vp.TopLeftX + vp.Width),
                                LONG(kEye)};
            r.list->RSSetViewports(1, &vp);
            r.list->RSSetScissorRects(1, &sc);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(100));
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            D3D12_RESOURCE_BARRIER b2[2] = {};
            b2[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            b2[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(2, b2);
            r.list->SetPipelineState(histogram ? histPso.Get() : csPso2.Get());
            r.list->SetComputeRootSignature(histogram ? hRoot.Get() : cRoot.Get());
            r.list->SetComputeRootDescriptorTable(0, gpuAt(histogram ? 300 : 200));
            r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
            D3D12_RESOURCE_STATES cAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (final) {  // the game's last pass: C into its display-format output D
                D3D12_RESOURCE_BARRIER fb[2] = {};
                fb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                r.list->ResourceBarrier(2, fb);
                r.list->SetPipelineState(finalPso.Get());
                r.list->SetComputeRootSignature(cRoot.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(500));
                r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET};
                r.list->ResourceBarrier(1, &fb[1]);
                cAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            b2[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
            b2[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, cAfter,
                                D3D12_RESOURCE_STATE_RENDER_TARGET};
            r.list->ResourceBarrier(2, b2);
            for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(3, b3);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        // The expected slice 1: the veil as our resample leaves it (each texel the veil at the eye UV its centre shows)
        // then sampled bilinearly by the pass, emulated (a bilinear sample of a linear ramp is its clamped coordinate).
        auto ramp = [](double t, double n) { return (std::clamp(t, 0.0, n - 1) + 0.5) / n; };
        auto ours = [&](int i, int j, int c) {
            i = std::clamp(i, 0, int(vw) - 1);
            j = std::clamp(j, 0, int(vh) - 1);
            double eu = 0, ev = 0;
            mv::veil_eye_uv(used, (i + 0.5) / vw, (j + 0.5) / vh, eu, ev);
            return c == 0 ? ramp(eu * vw - 0.5, vw) : ramp(ev * vh - 0.5, vh);
        };
        auto sampled = [&](double u, double v, int c) {
            const double tx = u * vw - 0.5, ty = v * vh - 0.5;
            const int i0 = static_cast<int>(std::floor(tx)), j0 = static_cast<int>(std::floor(ty));
            const double fx = tx - i0, fy = ty - j0;
            return (ours(i0, j0, c) * (1 - fx) + ours(i0 + 1, j0, c) * fx) * (1 - fy) +
                   (ours(i0, j0 + 1, c) * (1 - fx) + ours(i0 + 1, j0 + 1, c) * fx) * fy;
        };
        record(true);  // the scene: slice 1 holds both focus views
        mv::frame_from(g, 1.0, 0);
        const std::vector<float> a0 = read_slice(r, colour.Get(), 0), a1 = read_slice(r, colour.Get(), 1);
        const uint64_t draws0 = mv::count(mv::kPostDraws), disp0 = mv::count(mv::kPostDispatches),
                       veils0 = mv::count(mv::kVeilsResampled);
        const D3D12_VIEWPORT whole{0, 0, float(kAtlasW), float(kEye), 0, 1};
        postRecord(whole, false);
        const std::vector<float> b0 = read_slice(r, bTex.Get(), 0), b1 = read_slice(r, bTex.Get(), 1),
                                 c1 = read_slice(r, cTex.Get(), 1);
        int eyeWrong = 0, drawWrong = 0, veilWrong = 0, outsideTouched = 0, dispatchWrong = 0, cutTouched = 0;
        const UINT areaW = 2 * used.focusW, areaH = used.focusH;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const size_t i = (y * kAtlasW + x) * 4;
                const double u = (x + 0.5) / kAtlasW, v = (y + 0.5) / kEye;
                eyeWrong += close_to(b0[i], a0[i], 1e-4) && close_to(b0[i + 1], a0[i + 1], 1e-4) &&
                                    close_to(b0[i + 2], ramp(u * vw - 0.5, vw), 2e-3) &&
                                    close_to(b0[i + 3], ramp(v * vh - 0.5, vh) + 0.25, 2e-3)
                                ? 0
                                : 1;
                if (x < areaW && y < areaH) {
                    drawWrong += close_to(b1[i], a1[i], 1e-4) && close_to(b1[i + 1], a1[i + 1], 1e-4) ? 0 : 1;
                    veilWrong += close_to(b1[i + 2], sampled(u, v, 0), 2e-3) &&
                                         close_to(b1[i + 3], sampled(u, v, 1) + 0.25, 2e-3)
                                     ? 0
                                     : 1;
                    dispatchWrong +=
                        close_to(c1[i], b1[i] * 0.001, 1e-6) && close_to(c1[i + 3], b1[i + 3] * 0.001, 1e-6) ? 0 : 1;
                } else {
                    outsideTouched += b1[i] == -2.0f ? 0 : 1;
                    cutTouched += c1[i] == -3.0f ? 0 : 1;
                }
            }
        const bool counted = mv::count(mv::kPostDraws) == draws0 + 1 && mv::count(mv::kPostDispatches) == disp0 + 1 &&
                             mv::count(mv::kVeilsResampled) == veils0 + 1;
        std::snprintf(
            what, sizeof(what),
            "post: slice 0 as the game drew it (%d wrong); slice 1: the draw over the focus views (%d wrong), "
            "the veil resampled (%d wrong), the dispatch cut to them (%d wrong); outside untouched (%d, %d)",
            eyeWrong, drawWrong, veilWrong, dispatchWrong, outsideTouched, cutTouched);
        check(eyeWrong == 0 && drawWrong == 0 && veilWrong == 0 && dispatchWrong == 0 && outsideTouched == 0 &&
                  cutTouched == 0 && counted && errors("post draw and dispatch") == 0,
              what);
        // The slice probe on that first doubled dispatch (read once its list has run: the next frame): slice 0 left as
        // the game's dispatch wrote it, slice 1 its own.
        mv::frame_from(g, 1.0, 0);
        uint32_t probes = 0, changed = 0, differs = 0;
        mv::probe_last(probes, changed, differs);
        std::printf(
            "d3d12 multiview gate F1b probe: probes=%u slice0_changed=%u slice1_differs=%u post_on=%d -> %s\n", probes,
            changed, differs, mv::post_on() ? 1 : 0,
            probes >= 1 && changed == 0 && differs > 0 && mv::post_on() ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf(
            "d3d12 multiview gate F1b probe control: slice 1 against slice 0 differs in %u words (a compare that "
            "saw none would pass any slice 1) -> %s\n",
            differs, differs > 0 ? "FAIL as it must" : "CHECK (the control saw no difference)");
        check(probes >= 1 && changed == 0 && differs > 0 && mv::post_on() && errors("slice probe") == 0,
              "post: the slice probe finds slice 0 unchanged by our doubled dispatch and slice 1 its own; stage 1 on");
        // One eye's full-screen draw: its own focus view only (the viewport moved over it).
        postRecord({float(kEye), 0, float(kEye), float(kEye), 0, 1}, false);
        const std::vector<float> r1 = read_slice(r, bTex.Get(), 1);
        int rightWrong = 0;
        for (UINT y = 0; y < areaH; ++y)
            for (UINT x = 0; x < areaW; ++x) {
                const size_t i = (y * kAtlasW + x) * 4;
                rightWrong += x >= used.focusW ? (close_to(r1[i], a1[i], 1e-4) ? 0 : 1) : (r1[i] == -2.0f ? 0 : 1);
            }
        std::snprintf(what, sizeof(what),
                      "post: the right eye's full-screen draw drawn over the right focus view only (%d wrong)",
                      rightWrong);
        check(rightWrong == 0 && errors("post one eye") == 0, what);
        // A dispatch that writes a buffer too (a histogram): never doubled.
        const uint64_t single0 = mv::count(mv::kPostSingle);
        postRecord(whole, true);
        const std::vector<float> h1 = read_slice(r, cTex.Get(), 1);
        int histTouched = 0;
        for (UINT y = 0; y < areaH; ++y)
            for (UINT x = 0; x < areaW; ++x) histTouched += h1[(y * kAtlasW + x) * 4] == -3.0f ? 0 : 1;
        check(histTouched == 0 && mv::count(mv::kPostSingle) > single0 && errors("post histogram") == 0,
              "post: a dispatch writing a buffer too (a histogram) is never made on slice 1");
        // The same post dispatch on a compute list (async compute): kept single.
        {
            ComPtr<ID3D12CommandQueue> cq;
            ComPtr<ID3D12CommandAllocator> ca;
            ComPtr<ID3D12GraphicsCommandList> cl;
            const D3D12_COMMAND_QUEUE_DESC cqd{D3D12_COMMAND_LIST_TYPE_COMPUTE};
            r.device->CreateCommandQueue(&cqd, IID_PPV_ARGS(&cq));
            r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&ca));
            r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, ca.Get(), nullptr, IID_PPV_ARGS(&cl));
            // Direct: C cleared (both slices), B to a shader read, C to a UAV; compute: the dispatch; direct: back.
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            const float clearC[4] = {-3, -3, -3, -3};
            r.list->ClearRenderTargetView(cRtv, clearC, 0, nullptr);
            D3D12_RESOURCE_BARRIER cb2[2] = {};
            cb2[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            cb2[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(2, cb2);
            r.list->Close();
            ID3D12CommandList* one[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, one);
            r.wait();
            const uint64_t single1 = mv::count(mv::kPostSingle), disp1 = mv::count(mv::kPostDispatches);
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            cl->SetDescriptorHeaps(1, hs);
            cl->SetPipelineState(csPso2.Get());
            cl->SetComputeRootSignature(cRoot.Get());
            cl->SetComputeRootDescriptorTable(0, gpuAt(200));
            cl->Dispatch(kAtlasW / 8, kEye / 8, 1);
            cl->Close();
            ID3D12CommandList* two[] = {cl.Get()};
            cq->ExecuteCommandLists(1, two);
            ComPtr<ID3D12Fence> cf;
            r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cf));
            cq->Signal(cf.Get(), 1);
            r.queue->Wait(cf.Get(), 1);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            for (auto& x : cb2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(2, cb2);
            r.list->Close();
            r.queue->ExecuteCommandLists(1, one);
            r.wait();
            const std::vector<float> k1 = read_slice(r, cTex.Get(), 1);
            int asyncTouched = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x) asyncTouched += k1[(y * kAtlasW + x) * 4] == -3.0f ? 0 : 1;
            const bool asyncSingle =
                asyncTouched == 0 && mv::count(mv::kPostSingle) > single1 && mv::count(mv::kPostDispatches) == disp1;
            std::printf("d3d12 multiview gate F1b async: touched=%d kept_single=%d -> %s\n", asyncTouched,
                        asyncSingle ? 1 : 0, asyncSingle ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf(
                "d3d12 multiview gate F1b async control: the same dispatch on the direct list doubled "
                "(dispatch_wrong=%d) -> %s\n",
                dispatchWrong, dispatchWrong == 0 ? "FAIL as it must" : "CHECK");
            check(asyncSingle && errors("post async compute") == 0,
                  "post: the same dispatch on a compute list (async compute) is kept single, slice 1 untouched");
        }
        // A full-screen one-eye draw stage 1 keeps single (a table slot never recorded) isn't stage 2's: with stage 2
        // on, it isn't made again into the focus view as a per-eye draw.
        {
            mv::set_stages(mv::kStagePost | mv::kStagePerEye, true);
            ComPtr<ID3D12PipelineState> postPso2;  // (made with stage 2 on: a per-eye twin job kept for it)
            r.device->CreateGraphicsPipelineState(&fp, IID_PPV_ARGS(&postPso2));
            const uint64_t perEyeR0 = mv::count(mv::kPerEyeDoubled), waiting0 = mv::count(mv::kPerEyeWaiting),
                           single2 = mv::count(mv::kPostSingle);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), postPso2.Get());
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            const D3D12_VIEWPORT right{float(kEye), 0, float(kEye), float(kEye), 0, 1};
            const D3D12_RECT rsc{LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)};
            r.list->RSSetViewports(1, &right);
            r.list->RSSetScissorRects(1, &rsc);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(600));  // (slots never written: not recorded)
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);  // (recorded, never run: its table names nothing)
            r.list->Close();
            const bool notPerEye = mv::count(mv::kPerEyeDoubled) == perEyeR0 &&
                                   mv::count(mv::kPerEyeWaiting) == waiting0 && mv::count(mv::kPostSingle) > single2;
            check(notPerEye, "post: a full-screen draw stage 1 keeps single isn't taken by stage 2");
            mv::set_stages(mv::kStagePost, true);
        }
