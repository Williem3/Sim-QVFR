// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. The composite's rooms read through other view forms, and the upscaler in use with its hand-backs.
                        // ---- The composite's rooms read through other view forms. Accepted: a multisampled view
                        // of the single-sample rooms (Texture2DMS in the shader, loaded at sample 0); a 2D view of both
                        // mips of rooms with two, loaded at the pixel at mip 0. Each drawn over the focus texture at
                        // 1.5x and 2x equal to the sum computed from the focus textures. Refused, the line naming the
                        // binding, the view and the room: a 2D view from mip 1; the two-mip view sampled at TEXCOORD.
                        // Control: the old rule (a 2D view of the top mip only) refuses the multisampled view.
                        {
                            constexpr char kMsPs[] = R"(
Texture2DMS<float4> Acc : register(t0);
Texture2DMS<float4> Rev : register(t1);
Texture2DMS<float4> Flg : register(t2);
float4 main(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float4 a = Acc.Load(p, 0);
    float r = Rev.Load(p, 0).y;
    if (asuint(Flg.Load(p, 0).x) & 1) discard;
    return float4(a.xyz * (1 - r), 0);
})";
                            constexpr char kSampledPs[] = R"(
Texture2D<float4> Acc : register(t0);
Texture2D<float4> Rev : register(t1);
Texture2D<float4> Flg : register(t2);
SamplerState lin : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 a = Acc.SampleLevel(lin, uv, 0);
    float r = Rev.SampleLevel(lin, uv, 0).y;
    if (asuint(Flg.SampleLevel(lin, uv, 0).x) & 1) discard;
    return float4(a.xyz * (1 - r), 0);
})";
                            const auto msPs = dxil::compile_hlsl(kMsPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                            const auto smpPs = dxil::compile_hlsl(kSampledPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                            const ComPtr<ID3D12PipelineState> msPso = makePso(msPs, true),
                                                              msCtlPso = makePso(msPs, true),
                                                              pastPso = makePso(compositePs("", "pos.xy"), true),
                                                              smpPso = makePso(smpPs, true);
                            // Multisampled views of the three rooms (one sample), the exposure beside.
                            D3D12_SHADER_RESOURCE_VIEW_DESC msView{};
                            msView.Format = sv2.Format;
                            msView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
                            msView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                            for (int i = 0; i < 3; ++i)
                                r.device->CreateShaderResourceView(oit[i].Get(), &msView,
                                                                   cpuAt(big.Get(), 1200 + UINT(i)));
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1203), cpuAt(stage.Get(), 2),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            const int viewErr = errors("focus textures: a multisampled view of a single-sample room");
                            // Rooms of two mips (drawn into mip 0), viewed through a 2D view of both and one from mip 1.
                            D3D12_RESOURCE_DESC md2 = od;
                            md2.MipLevels = 2;
                            ComPtr<ID3D12Resource> oitM[3];
                            ComPtr<ID3D12DescriptorHeap> oitMRtvHeap;
                            r.device->CreateDescriptorHeap(&ohd, IID_PPV_ARGS(&oitMRtvHeap));
                            D3D12_CPU_DESCRIPTOR_HANDLE oitMRtv[3];
                            D3D12_SHADER_RESOURCE_VIEW_DESC mv2 = sv2, mvPast = sv2;
                            mv2.Texture2D.MipLevels = 2;
                            mvPast.Texture2D.MostDetailedMip = 1;
                            D3D12_RENDER_TARGET_VIEW_DESC mrv0{};
                            mrv0.Format = sv2.Format;
                            mrv0.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                            for (int i = 0; i < 3; ++i) {
                                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md2,
                                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                                  IID_PPV_ARGS(&oitM[i]));
                                oitMRtv[i] = oitMRtvHeap->GetCPUDescriptorHandleForHeapStart();
                                oitMRtv[i].ptr += SIZE_T(i) * rtvStep;
                                r.device->CreateRenderTargetView(oitM[i].Get(), &mrv0, oitMRtv[i]);
                                r.device->CreateShaderResourceView(oitM[i].Get(), &mv2,
                                                                   cpuAt(big.Get(), 1210 + UINT(i)));
                                r.device->CreateShaderResourceView(oitM[i].Get(), i == 0 ? &mvPast : &mv2,
                                                                   cpuAt(big.Get(), 1220 + UINT(i)));
                            }
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1213), cpuAt(stage.Get(), 2),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1223), cpuAt(stage.Get(), 2),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            const int viewLines0 = log_count_here("remade over its focus texture as");
                            auto formAt = [&](ID3D12PipelineState* p, int (&cw)[2], UINT(&cwW)[2]) {
                                for (int k = 0; k < 2; ++k)
                                    for (int i = 0; i < 5; ++i) oitFrame(densities[k], p, cw[k], cwW[k]);
                            };
                            int msWrong[2] = {-9, -9}, mipWrong[2] = {-9, -9};
                            UINT msW[2] = {}, mipW[2] = {};
                            curTable = 1200;
                            formAt(msPso.Get(), msWrong, msW);
                            curRooms = oitM, curRtv = oitMRtv, curTable = 1210;
                            formAt(compPso.Get(), mipWrong, mipW);
                            const int viewLines = log_count_here("remade over its focus texture as") - viewLines0;
                            const int formErr = errors("focus textures: view forms");
                            const bool formsOk = msWrong[0] == 0 && msWrong[1] == 0 && msW[0] == 192 && msW[1] == 256 &&
                                                 mipWrong[0] == 0 && mipWrong[1] == 0 && mipW[0] == 192 &&
                                                 mipW[1] == 256 && viewLines >= 2 && formErr == 0 && viewErr == 0;
                            std::printf(
                                "d3d12 multiview gate focus-textures view forms on the GPU: MS of one sample 1.5x %u "
                                "wrong=%d 2x %u wrong=%d (view errors %d); 2D of two mips loaded at mip 0 1.5x %u "
                                "wrong=%d 2x %u wrong=%d; remade-view lines=%d errors=%d -> %s\n",
                                msW[0], msWrong[0], msW[1], msWrong[1], viewErr, mipW[0], mipWrong[0], mipW[1],
                                mipWrong[1], viewLines, formErr, formsOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf("     log: %s\n", log_last_here("remade over its focus texture as").c_str());
                            check(formsOk,
                                  "focus textures: a composite reading its rooms through multisampled views of one "
                                  "sample, or 2D views of two mips loaded at mip 0, matches the sum at 1.5x and 2x");
                            // The per-second line's skips with a set in use: a dispatch that isn't the game's MSAA
                            // resolve counts as neither a mask depth fill under MSAA nor a resolve (ACE's run counted
                            // ~130 a frame with no MSAA). Control: the rule before counts each one.
                            {
                                const auto ecs = dxil::compile_hlsl("[numthreads(1, 1, 1)] void main() {}",
                                                                    {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                                const auto eBlob = serialize({0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                                ComPtr<ID3D12RootSignature> eRoot;
                                r.device->CreateRootSignature(0, eBlob.data(), eBlob.size(), IID_PPV_ARGS(&eRoot));
                                D3D12_COMPUTE_PIPELINE_STATE_DESC ecd{};
                                ecd.pRootSignature = eRoot.Get();
                                ecd.CS = {ecs.data(), ecs.size()};
                                ComPtr<ID3D12PipelineState> ePso;
                                r.device->CreateComputePipelineState(&ecd, IID_PPV_ARGS(&ePso));
                                auto dispatches = [&](int n) {
                                    r.allocator->Reset();
                                    r.list->Reset(r.allocator.Get(), ePso.Get());
                                    r.list->SetComputeRootSignature(eRoot.Get());
                                    for (int i = 0; i < n; ++i) r.list->Dispatch(1, 1, 1);
                                    r.list->Close();
                                    ID3D12CommandList* lists[] = {r.list.Get()};
                                    r.queue->ExecuteCommandLists(1, lists);
                                    r.wait();
                                };
                                const char* kMaskSkip = "a mask depth fill under MSAA";
                                const char* kResolve = "the game's MSAA resolve";
                                const bool setOn = mv::focus_textures_epoch() != 0;
                                const uint64_t m0 = mv::focus_textures_skipped(kMaskSkip),
                                               q0 = mv::focus_textures_skipped(kResolve);
                                dispatches(10);
                                const uint64_t m1 = mv::focus_textures_skipped(kMaskSkip),
                                               q1 = mv::focus_textures_skipped(kResolve);
                                mv::focus_textures_old_rooms_rule(16);
                                dispatches(10);
                                mv::focus_textures_old_rooms_rule(0);
                                const uint64_t m2 = mv::focus_textures_skipped(kMaskSkip);
                                const bool skipOk = setOn && m1 == m0 && q1 == q0 && errors("msaa skip count") == 0;
                                std::printf(
                                    "d3d12 multiview gate focus-textures msaa skip count: set in use=%d, 10 plain "
                                    "dispatches counted mask=%llu resolve=%llu -> %s\n",
                                    setOn, static_cast<unsigned long long>(m1 - m0),
                                    static_cast<unsigned long long>(q1 - q0), skipOk ? "PASS" : "CHECK");
                                std::printf(
                                    "d3d12 multiview gate focus-textures msaa skip count control: the rule before, "
                                    "counted %llu -> %s\n",
                                    static_cast<unsigned long long>(m2 - m1),
                                    m2 - m1 >= 10 ? "FAIL as it must" : "CHECK (not counted)");
                                check(skipOk && m2 - m1 >= 10,
                                      "focus textures: a dispatch that isn't the game's MSAA resolve isn't counted "
                                      "as an MSAA skip; the rule before counted it");
                            }
                            // mv12_aa_trace: a dispatch kept single reading three rooms and writing an atlas-size
                            // texture outside them is said once with its bindings; off (the default), nothing.
                            {
                                constexpr char kTraceCs[] = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
Texture2D<float4> C : register(t2);
RWTexture2D<float4> O : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { O[id.xy] = A[id.xy] + B[id.xy] + C[id.xy]; })";
                                const auto tcs = dxil::compile_hlsl(kTraceCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                                D3D12_DESCRIPTOR_RANGE tr[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
                                                                {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
                                D3D12_ROOT_PARAMETER tp2{};
                                tp2.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                                tp2.DescriptorTable = {2, tr};
                                const auto tBlob = serialize({1, &tp2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                                ComPtr<ID3D12RootSignature> tRoot;
                                r.device->CreateRootSignature(0, tBlob.data(), tBlob.size(), IID_PPV_ARGS(&tRoot));
                                D3D12_COMPUTE_PIPELINE_STATE_DESC tcd{};
                                tcd.pRootSignature = tRoot.Get();
                                tcd.CS = {tcs.data(), tcs.size()};
                                ComPtr<ID3D12PipelineState> tPso, tPsoOff;
                                r.device->CreateComputePipelineState(&tcd, IID_PPV_ARGS(&tPso));
                                r.device->CreateComputePipelineState(&tcd, IID_PPV_ARGS(&tPsoOff));
                                D3D12_RESOURCE_DESC ud = od;
                                ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                                ComPtr<ID3D12Resource> uTex;
                                {
                                    const mv::OwnScope own;  // (never a room)
                                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud,
                                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                                      IID_PPV_ARGS(&uTex));
                                }
                                for (int i = 0; i < 3; ++i)
                                    r.device->CreateShaderResourceView(oit[i].Get(), &sv2,
                                                                       cpuAt(big.Get(), 1230 + UINT(i)));
                                r.device->CreateUnorderedAccessView(uTex.Get(), nullptr, nullptr,
                                                                    cpuAt(big.Get(), 1233));
                                auto traced = [&](ID3D12PipelineState* p) {
                                    r.allocator->Reset();
                                    r.list->Reset(r.allocator.Get(), p);
                                    ID3D12DescriptorHeap* hs[] = {big.Get()};
                                    r.list->SetDescriptorHeaps(1, hs);
                                    D3D12_RESOURCE_BARRIER b3[3] = {};
                                    for (int i = 0; i < 3; ++i)
                                        b3[i].Transition = {oit[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                                    r.list->ResourceBarrier(3, b3);
                                    r.list->SetComputeRootSignature(tRoot.Get());
                                    r.list->SetComputeRootDescriptorTable(0, gpuAt(1230));
                                    r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                                    for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                                    r.list->ResourceBarrier(3, b3);
                                    r.list->Close();
                                    ID3D12CommandList* lists[] = {r.list.Get()};
                                    r.queue->ExecuteCommandLists(1, lists);
                                    r.wait();
                                };
                                const int t0 = log_count_here("focus aa: trace:");
                                traced(tPsoOff.Get());
                                const int traceOffLines = log_count_here("focus aa: trace:") - t0;
                                mv::focus_aa_trace_for_tests(true);
                                traced(tPso.Get());
                                traced(tPso.Get());
                                mv::focus_aa_trace_for_tests(false);
                                const int onLines = log_count_here("focus aa: trace:") - t0;
                                const std::string tLine = log_last_here("focus aa: trace:");
                                const bool traceOk = onLines == 1 && tLine.find("reads 3:") != std::string::npos &&
                                                     tLine.find("t2 space 0") != std::string::npos &&
                                                     tLine.find("a room") != std::string::npos &&
                                                     tLine.find("[u0 space 0") != std::string::npos &&
                                                     errors("focus aa trace") == 0;
                                std::printf(
                                    "d3d12 multiview gate focus aa trace: on, said %d time(s) for two dispatches "
                                    "-> %s\n",
                                    onLines, traceOk ? "PASS" : "CHECK");
                                std::printf("     log: %s\n", tLine.c_str());
                                std::printf("d3d12 multiview gate focus aa trace control: off, said %d -> %s\n",
                                            traceOffLines, traceOffLines == 0 ? "FAIL as it must (nothing)" : "CHECK");
                                check(traceOk && traceOffLines == 0,
                                      "focus aa trace: a pass reading three textures into an atlas-size one said once "
                                      "with its bindings when on, never when off");
                                // Its shaders: one made before the key was on said not kept; one made with it on
                                // saved once beside the log (named by the hash the trace prints), its root arguments
                                // said once, its root CBV's rows 0-3 copied on the GPU and said frames later.
                                {
                                    constexpr char kTraceCs2[] = R"(
cbuffer K : register(b0) { float4 k; };
cbuffer P : register(b1) { float4 rows[4]; };
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
Texture2D<float4> C : register(t2);
RWTexture2D<float4> O : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    O[id.xy] = (A[id.xy] + B[id.xy] + C[id.xy]) * k.x + rows[3];
})";
                                    const auto tcs2 =
                                        dxil::compile_hlsl(kTraceCs2, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                                    D3D12_ROOT_PARAMETER tp3[3] = {tp2, {}, {}};
                                    tp3[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                                    tp3[1].Constants = {0, 0, 4};
                                    tp3[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                                    tp3[2].Descriptor = {1, 0};
                                    const auto t3Blob = serialize({3, tp3, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                                    ComPtr<ID3D12RootSignature> t3Root;
                                    r.device->CreateRootSignature(0, t3Blob.data(), t3Blob.size(),
                                                                  IID_PPV_ARGS(&t3Root));
                                    const float rowsIn[16] = {1.5f, 2.5f, 3.5f, 4.5f, 5,  6,  7,  8,
                                                              9,    10,   11,   12,   13, 14, 15, 16.25f};
                                    D3D12_RESOURCE_DESC cbd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                                            0,
                                                            256,
                                                            1,
                                                            1,
                                                            1,
                                                            DXGI_FORMAT_UNKNOWN,
                                                            {1, 0},
                                                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                                            D3D12_RESOURCE_FLAG_NONE};
                                    const D3D12_HEAP_PROPERTIES upH{D3D12_HEAP_TYPE_UPLOAD};
                                    ComPtr<ID3D12Resource> cb;
                                    r.device->CreateCommittedResource(&upH, D3D12_HEAP_FLAG_NONE, &cbd,
                                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                      IID_PPV_ARGS(&cb));
                                    void* cm = nullptr;
                                    cb->Map(0, nullptr, &cm);
                                    std::memcpy(cm, rowsIn, sizeof(rowsIn));
                                    cb->Unmap(0, nullptr);
                                    const int n0 = log_count_here("focus aa: trace shader:"),
                                              args0 = log_count_here("focus aa: trace args:");
                                    mv::focus_aa_trace_for_tests(true);
                                    D3D12_COMPUTE_PIPELINE_STATE_DESC tcd2{};
                                    tcd2.pRootSignature = t3Root.Get();
                                    tcd2.CS = {tcs2.data(), tcs2.size()};
                                    ComPtr<ID3D12PipelineState> tPso2;
                                    r.device->CreateComputePipelineState(&tcd2, IID_PPV_ARGS(&tPso2));
                                    for (int k = 0; k < 2; ++k) {
                                        r.allocator->Reset();
                                        r.list->Reset(r.allocator.Get(), tPso2.Get());
                                        ID3D12DescriptorHeap* hs[] = {big.Get()};
                                        r.list->SetDescriptorHeaps(1, hs);
                                        D3D12_RESOURCE_BARRIER b3[3] = {};
                                        for (int i = 0; i < 3; ++i)
                                            b3[i].Transition = {oit[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                                D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                                        r.list->ResourceBarrier(3, b3);
                                        r.list->SetComputeRootSignature(t3Root.Get());
                                        r.list->SetComputeRootDescriptorTable(0, gpuAt(1230));
                                        const float kv[4] = {0.75f, 0, 0, 0};
                                        r.list->SetComputeRoot32BitConstants(1, 4, kv, 0);
                                        r.list->SetComputeRootConstantBufferView(2, cb->GetGPUVirtualAddress());
                                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                                        r.list->ResourceBarrier(3, b3);
                                        r.list->Close();
                                        ID3D12CommandList* lists[] = {r.list.Get()};
                                        r.queue->ExecuteCommandLists(1, lists);
                                        r.wait();
                                    }
                                    for (int k = 0; k < 6; ++k) mv::frame_from(g, 1.0, 0);  // (the rows read back)
                                    mv::focus_aa_trace_for_tests(false);
                                    uint64_t h2 = 14695981039346656037ull;
                                    for (const uint8_t c : tcs2) h2 = (h2 ^ c) * 1099511628211ull;
                                    char file[40];
                                    std::snprintf(file, sizeof(file), "cs_%016llx.dxil",
                                                  static_cast<unsigned long long>(h2));
                                    const std::filesystem::path saved =
                                        std::filesystem::path(simqvfr::log_directory()) / L"mv12-aa-trace" / file;
                                    std::error_code fec;
                                    const uintmax_t savedBytes = std::filesystem::file_size(saved, fec);
                                    const int shaderLines = log_count_here("focus aa: trace shader:") - n0,
                                              argLines = log_count_here("focus aa: trace args:") - args0;
                                    const std::string notKept = log_last_here("not saved: its bytes weren't kept");
                                    const std::string argsLine = log_last_here("focus aa: trace args:");
                                    const std::string cbLine = log_last_here("focus aa: trace cb values:");
                                    const bool shaderOk =
                                        !fec && savedBytes == tcs2.size() && shaderLines == 1 && argLines == 1 &&
                                        !notKept.empty() &&
                                        argsLine.find("p1 constants: 0=0x3f400000(0.75)") != std::string::npos &&
                                        argsLine.find("p2 CBV 0x") != std::string::npos &&
                                        cbLine.find("r0 = (1.5, 2.5, 3.5, 4.5") != std::string::npos &&
                                        cbLine.find("r3 = (13, 14, 15, 16.25") != std::string::npos &&
                                        errors("focus aa trace shaders") == 0;
                                    std::printf(
                                        "d3d12 multiview gate focus aa trace shaders: saved=%llu B of %zu, shader "
                                        "lines=%d, args lines=%d, not-kept said=%d, cb rows said=%d -> %s\n",
                                        static_cast<unsigned long long>(fec ? 0 : savedBytes), tcs2.size(), shaderLines,
                                        argLines, notKept.empty() ? 0 : 1, cbLine.empty() ? 0 : 1,
                                        shaderOk ? "PASS" : "CHECK");
                                    std::printf("     log: %s\n     log: %s\n     log: %s\n     log: %s\n",
                                                log_last_here("focus aa: trace shader:").c_str(), notKept.c_str(),
                                                argsLine.c_str(), cbLine.c_str());
                                    check(shaderOk,
                                          "focus aa trace: a named pass's shader saved once beside the log, its root "
                                          "arguments and root CBV rows said once; one made before the key said "
                                          "not kept");
                                    std::filesystem::remove(saved, fec);
                                }
                            }
                            // Refused forms (their lines checked for the binding, the view and the room); the control.
                            mv::frame_from(g, 1.0, 0);
                            curRooms = oit, curRtv = oitRtv, curTable = 1200;
                            mv::focus_textures_old_rooms_rule(32);
                            const bool ctlRefused = refusedBy(msCtlPso.Get(), 3.5, false, "view dimension 6");
                            mv::focus_textures_old_rooms_rule(0);
                            curRooms = oitM, curRtv = oitMRtv, curTable = 1220;
                            const bool pastRefused = refusedBy(pastPso.Get(), 3.0, false, "first mip 1, mips 1");
                            const std::string pastLine = log_last_here("focus textures: refused by pipeline");
                            const bool pastFull = pastLine.find("binding t0 space 0") != std::string::npos &&
                                                  pastLine.find("past the top") != std::string::npos &&
                                                  pastLine.find("mips 2, samples 1") != std::string::npos &&
                                                  pastLine.find("desc yes; room ") != std::string::npos;
                            curTable = 1210;
                            const bool smpRefused = refusedBy(smpPso.Get(), 3.5, false, "several mips");
                            curRooms = oit, curRtv = oitRtv, curTable = 710;
                            std::printf(
                                "d3d12 multiview gate focus-textures view forms refused: 2D from mip 1 refused=%d "
                                "(full line %d), two mips sampled at TEXCOORD refused=%d -> %s\n",
                                pastRefused, pastFull, smpRefused,
                                pastRefused && pastFull && smpRefused ? "PASS" : "CHECK (one was taken)");
                            std::printf("     log: %s\n", pastLine.c_str());
                            std::printf(
                                "d3d12 multiview gate focus-textures view forms control: the old rule (2D top mip "
                                "only) on the multisampled view refused=%d -> %s\n",
                                ctlRefused, ctlRefused ? "FAIL as it must" : "CHECK (it was taken)");
                            check(pastRefused && pastFull && smpRefused && ctlRefused &&
                                      errors("focus textures: view forms refused") == 0,
                                  "focus textures: a 2D view from mip 1 and a two-mip view sampled at TEXCOORD each "
                                  "refuse the set with the full line; the old rule refuses the multisampled view");
                            mv::frame_from(g, 1.0, 0);
                        }
                    }
                    // ---- The upscaler in use (focus_source each frame, its output handed back into M's focus views,
                    // read by the final pass): live size changes with no hand-back in the first frame of each new set.
                    // Every image shown carries the hand-back (M's channel = the upscaled value), never M's own content:
                    // the last good image is held meanwhile. Control: that hold off, the unprocessed frames show.
                    {
                        mv::set_stages(mv::kStagePost | mv::kStageDlss, false);
                        constexpr float kUp = 0.8f;
                        std::map<uint64_t, ComPtr<ID3D12Resource>> upBySize;  // (the upscaled image, cleared)
                        ComPtr<ID3D12DescriptorHeap> upHeap;
                        const D3D12_DESCRIPTOR_HEAP_DESC uhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                        r.device->CreateDescriptorHeap(&uhd, IID_PPV_ARGS(&upHeap));
                        bool handNow = true;
                        int handedN = 0;
                        between = [&]() {
                            mv::FocusSource src{};
                            if (!mv::focus_source(r.list.Get(), mTex.Get(), src) || !handNow) return;
                            for (int e = 0; e < 2; ++e) {
                                const UINT w = src.rect[e][2], h = src.rect[e][3];
                                ComPtr<ID3D12Resource>& up = upBySize[uint64_t(w) << 32 | h];
                                if (!up) {
                                    D3D12_RESOURCE_DESC ud = md;
                                    ud.Width = w, ud.Height = h;
                                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud,
                                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                                      IID_PPV_ARGS(&up));
                                }
                                r.device->CreateRenderTargetView(up.Get(), &mrv,
                                                                 upHeap->GetCPUDescriptorHandleForHeapStart());
                                const float uc[4] = {kUp, 0, 0, 0};
                                r.list->ClearRenderTargetView(upHeap->GetCPUDescriptorHandleForHeapStart(), uc, 0,
                                                              nullptr);
                                handedN += mv::focus_hand_back(r.list.Get(), mTex.Get(), e, up.Get(),
                                                               D3D12_RESOURCE_STATE_RENDER_TARGET);
                            }
                        };
                        // The image's G channel (M, read at TEXCOORD) over every pixel: counts of the upscaled value
                        // and of anything else.
                        auto upscaled = [&](int& other) {
                            other = 0;
                            ID3D12Resource* img = nullptr;
                            D3D12_RESOURCE_STATES st{};
                            if (!mv::debug_image(img, st) || !img) return -1;
                            const UINT iw = UINT(img->GetDesc().Width), ih = img->GetDesc().Height;
                            UINT pitch = 0;
                            const std::vector<uint8_t> q = bytesP(img, st, iw, ih, pitch);
                            int ok = 0;
                            for (UINT y = 0; y < ih; ++y)
                                for (UINT x = 0; x < iw; ++x)
                                    (close_to(q[y * pitch + x * 4 + 1] / 255.0, srgb(kUp), 2.5 / 255) ? ok : other) +=
                                        1;
                            return ok;
                        };
                        const double sizes[] = {3.0, 3.0, 3.0, 4.0, 4.0, 4.0, 1.0, 1.0, 3.5, 3.5, 3.5, 4.0, 4.0};
                        auto sweepUp = [&](int& shownN, int& unprocessed, int& skipped) {
                            shownN = unprocessed = skipped = 0;
                            double setFor = 1.0,
                                   setBefore = 1.0;  // (the density the list's set was made for, and before)
                            mv::frame_from(g, 1.0, 0);
                            for (const double d : sizes) {
                                handNow = !(setFor >= 3.0 && setFor != setBefore);  // (a new set's first frame: none)
                                skipped += handNow ? 0 : 1;
                                frame(d, acePso.Get(), true);
                                setBefore = setFor;
                                setFor = d;
                                int other = 0;
                                const int ok = upscaled(other);
                                if (ok < 0) continue;
                                ++shownN;
                                unprocessed += other ? 1 : 0;
                            }
                        };
                        const int holdLines0 = log_count_here("focus textures: focus image held: no hand-back");
                        int shownA = 0, unprocA = 0, skipA = 0, shownB = 0, unprocB = 0, skipB = 0;
                        sweepUp(shownA, unprocA, skipA);
                        const int holdLines =
                            log_count_here("focus textures: focus image held: no hand-back") - holdLines0;
                        mv::focus_textures_hand_hold_off(true);
                        sweepUp(shownB, unprocB, skipB);
                        mv::focus_textures_hand_hold_off(false);
                        const std::function<void()> upBetween = between;  // (the gates below: the same upscaler)
                        between = nullptr;
                        const int upErr = errors("focus textures: the upscaler's first frames");
                        const bool upOk = skipA >= 3 && shownA >= 6 && unprocA == 0 && shownA == 13 && holdLines >= 1 &&
                                          handedN > 0 && upErr == 0;
                        std::printf(
                            "d3d12 multiview gate focus-textures first hand-back: %zu frames, %d without a hand-back, "
                            "shown=%d unprocessed=%d, hold lines=%d, errors=%d -> %s\n",
                            sizeof(sizes) / sizeof(sizes[0]), skipA, shownA, unprocA, holdLines, upErr,
                            upOk ? "PASS" : "CHECK (see the numbers)");
                        std::printf("     log: %s\n",
                                    log_last_here("focus textures: focus image held: no hand-back").c_str());
                        std::printf(
                            "d3d12 multiview gate focus-textures first hand-back control: the hold off, shown=%d "
                            "unprocessed=%d -> %s\n",
                            shownB, unprocB, unprocB > 0 ? "FAIL as it must" : "CHECK (nothing unprocessed shown)");
                        check(upOk && unprocB > 0,
                              "focus textures: with the upscaler in use, no frame shows the focus views before the "
                              "first hand-back into their set (the last good image held)");
                        // ---- The wait for a set's first hand-back, counted from its first use: inputs taken every
                        // other frame and never handed back, refused 30 frames on (the count before it started over
                        // at each frame without inputs: never refused, the control); inputs every frame and none
                        // handed back, refused only once 30 frames and the time both passed (the control: frames
                        // alone).
                        {
                            int k = 0, every = 1;  // (the upscaler's frames; outlive noHand: `between` reads them)
                            auto noHand = [&](int everyN, bool oldRule, uint32_t ms, int n) {
                                mv::focus_textures_old_hand_rule(oldRule);
                                mv::focus_textures_no_hand_ms(ms);
                                k = 0, every = everyN;
                                between = [&]() {
                                    mv::FocusSource src{};
                                    if (k++ % every == 0) mv::focus_source(r.list.Get(), mTex.Get(), src);
                                };
                                frame(1.0, acePso.Get(), true);
                                frame(3.0, acePso.Get(), true);  // (the set made)
                                int refusedAt = -1;
                                for (int i = 0; i < n && refusedAt < 0; ++i) {
                                    frame(3.0, acePso.Get(), true);
                                    uint32_t w = 0, h = 0;
                                    mv::focus_textures_size(w, h);
                                    if (!w) refusedAt = i + 1;
                                }
                                return refusedAt;
                            };
                            auto restore = [&]() {
                                between = nullptr;
                                mv::focus_textures_old_hand_rule(false);
                                mv::focus_textures_no_hand_ms(1000);
                                frame(1.0, acePso.Get(), true);  // (another size: the refusal let go)
                            };
                            const int alt = noHand(2, false, 0, 60);
                            restore();
                            const int altCtl = noHand(2, true, 0, 60);
                            restore();
                            const int timed = noHand(1, false, 60000, 45);  // (not before the time passed)
                            mv::focus_textures_no_hand_ms(0);
                            frame(3.0, acePso.Get(), true);
                            uint32_t tw = 0, th = 0;
                            mv::focus_textures_size(tw, th);
                            const bool timedThen = tw == 0;
                            restore();
                            const int timedCtl = noHand(1, true, 60000, 45);
                            restore();
                            const int waitErr = errors("focus textures: the wait for a first hand-back");
                            const bool waitOk = alt >= 30 && alt <= 34 && timed < 0 && timedThen && waitErr == 0;
                            std::printf(
                                "d3d12 multiview gate focus-textures first hand-back wait: inputs every other frame, "
                                "none handed back: refused at frame %d; every frame with 60 s: refused in 45 "
                                "frames=%d, at the time=%d; errors=%d -> %s\n",
                                alt, timed > 0 ? 1 : 0, timedThen ? 1 : 0, waitErr,
                                waitOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf("     log: %s\n", log_last_here("handed none back into them").c_str());
                            std::printf(
                                "d3d12 multiview gate focus-textures first hand-back wait control: the count started "
                                "over by frames without inputs, refused at %d; frames alone, refused at %d -> %s\n",
                                altCtl, timedCtl, altCtl < 0 && timedCtl > 0 ? "FAIL as it must" : "CHECK");
                            check(waitOk && altCtl < 0 && timedCtl > 0,
                                  "focus textures: a set never handed back into is refused 30 frames and the time "
                                  "after its first use, whatever frames went without inputs");
                        }
                        // ---- After the first hand-back, a frame without one is drawn as slice 1 draws it: inputs
                        // every frame, handed back every third, 60 frames: no hold, the set kept. Control: the rule
                        // before (a frame without one after another held).
                        {
                            auto third = [&](bool oldRule, uint64_t& holdsOut, bool& keptOut) {
                                mv::focus_textures_old_hand_rule(oldRule);
                                between = upBetween;
                                handNow = true;
                                frame(1.0, acePso.Get(), true);
                                frame(3.0, acePso.Get(), true);  // (the set made)
                                const uint64_t h0 = mv::focus_textures_holds();
                                for (int i = 0; i < 60; ++i) {
                                    handNow = i % 3 == 0;
                                    frame(3.0, acePso.Get(), true);
                                }
                                holdsOut = mv::focus_textures_holds() - h0;
                                uint32_t w = 0, h = 0;
                                mv::focus_textures_size(w, h);
                                keptOut = w == 96;
                                between = nullptr;
                                handNow = true;
                                mv::focus_textures_old_hand_rule(false);
                                frame(1.0, acePso.Get(), true);
                            };
                            uint64_t holds = 0, holdsCtl = 0;
                            bool setKept = false, keptCtl = false;
                            third(false, holds, setKept);
                            third(true, holdsCtl, keptCtl);
                            const int thirdErr = errors("focus textures: hand-backs every third frame");
                            const bool thirdOk = holds == 0 && setKept && thirdErr == 0;
                            std::printf(
                                "d3d12 multiview gate focus-textures missing hand-back: every third frame, 60 frames: "
                                "held=%llu set kept=%d errors=%d -> %s\n",
                                static_cast<unsigned long long>(holds), setKept ? 1 : 0, thirdErr,
                                thirdOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf(
                                "d3d12 multiview gate focus-textures missing hand-back control: the rule before, "
                                "held=%llu -> %s\n",
                                static_cast<unsigned long long>(holdsCtl),
                                holdsCtl > 0 ? "FAIL as it must" : "CHECK (nothing held)");
                            check(thirdOk && holdsCtl > 0,
                                  "focus textures: after the first hand-back, a frame without one isn't held");
                        }
                        // ---- A room added (the set made again, a new epoch): a texture that had a hand-back keeps
                        // the hold off. Control: the hold by the set's epoch alone.
                        {
                            auto roomAdded = [&](uint32_t bits, uint64_t& holds, bool& newEpoch) {
                                between = upBetween;
                                handNow = true;
                                frame(1.0, acePso.Get(), true);
                                for (int i = 0; i < 3; ++i) frame(3.0, acePso.Get(), true);
                                mv::focus_textures_old_rooms_rule(bits);
                                const uint64_t e0 = mv::focus_textures_epoch();
                                D3D12_RESOURCE_DESC xd = colour->GetDesc();
                                ComPtr<ID3D12Resource> extra;
                                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &xd,
                                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                                  IID_PPV_ARGS(&extra));
                                frame(3.0, acePso.Get(), true);  // (made again at its end: the room came)
                                newEpoch = mv::focus_textures_epoch() != e0;
                                const uint64_t h0 = mv::focus_textures_holds();
                                handNow = false;
                                frame(3.0, acePso.Get(), true);  // (inputs taken, none handed back)
                                holds = mv::focus_textures_holds() - h0;
                                handNow = true;
                                extra.Reset();
                                frame(3.0, acePso.Get(), true);
                                mv::focus_textures_old_rooms_rule(0);
                                between = nullptr;
                                frame(1.0, acePso.Get(), true);
                            };
                            uint64_t holds = 0, holdsCtl = 0;
                            bool newE = false, newECtl = false;
                            roomAdded(0, holds, newE);
                            roomAdded(8, holdsCtl, newECtl);
                            const int raErr = errors("focus textures: a room added after the first hand-back");
                            const bool raOk = newE && holds == 0 && raErr == 0;
                            std::printf(
                                "d3d12 multiview gate focus-textures room added: new epoch=%d, held after it=%llu "
                                "errors=%d -> %s\n",
                                newE ? 1 : 0, static_cast<unsigned long long>(holds), raErr,
                                raOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf(
                                "d3d12 multiview gate focus-textures room added control: the hold by epoch alone, "
                                "held=%llu -> %s\n",
                                static_cast<unsigned long long>(holdsCtl),
                                newECtl && holdsCtl > 0 ? "FAIL as it must" : "CHECK");
                            check(raOk && newECtl && holdsCtl > 0,
                                  "focus textures: a set made again for a room keeps the hold off for textures that "
                                  "had a hand-back");
                        }
                        mv::set_stages(mv::kStagePost, false);
                    }
