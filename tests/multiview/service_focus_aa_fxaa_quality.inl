// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. focus_aa with FXAA after the tonemap and with lensDirt, and focus quality's full-size output.
                    // ACE on track: FXAA after the tonemap. In one list: the trigger armed, the tonemap over C into
                    // L (a display-referred room), the final pass a copy of L. The focus AA goes into the scene copy,
                    // which only the display tail's first pass reads: our deferred list draws the tail again before
                    // the final pass, so the mark reaches the focus image. Control: the tail not drawn again there
                    // (its passes once, in the game's list, before the AA): no mark.
                    int tailMarked = 0, tailCtlMarked = 0, tailRest = 0;
                    int oursMarked = 0, oursCtlMarked = 0, oursRest = 0;
                    bool oursOutside = false;
                    {
                        static const char kCopyPs2[] = R"(
Texture2D<float4> A : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target { return A.Load(int3(pos.xy, 0)); })";
                        const auto cps2 = dxil::compile_hlsl(kCopyPs2, {L"-T", L"ps_6_0", L"-E", L"main"}, &verr);
                        D3D12_GRAPHICS_PIPELINE_STATE_DESC cpd2 = fp;
                        cpd2.PS = {cps2.data(), cps2.size()};
                        cpd2.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        ComPtr<ID3D12PipelineState> copyPso2;
                        r.device->CreateGraphicsPipelineState(&cpd2, IID_PPV_ARGS(&copyPso2));
                        D3D12_RESOURCE_DESC ld2 = colour->GetDesc();
                        ld2.DepthOrArraySize = 1;
                        ld2.MipLevels = 1;
                        ld2.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        ld2.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                        ComPtr<ID3D12Resource> lAce;
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld2,
                                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                          IID_PPV_ARGS(&lAce));
                        ComPtr<ID3D12DescriptorHeap> lh;
                        const D3D12_DESCRIPTOR_HEAP_DESC lhd2{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                        r.device->CreateDescriptorHeap(&lhd2, IID_PPV_ARGS(&lh));
                        const D3D12_CPU_DESCRIPTOR_HANDLE lAceRtv = lh->GetCPUDescriptorHandleForHeapStart();
                        D3D12_RENDER_TARGET_VIEW_DESC lv2{};
                        lv2.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        lv2.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        r.device->CreateRenderTargetView(lAce.Get(), &lv2, lAceRtv);
                        D3D12_SHADER_RESOURCE_VIEW_DESC ls2{};
                        ls2.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        ls2.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        ls2.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        ls2.Texture2D.MipLevels = 1;
                        for (UINT k = 0; k < 3; ++k)
                            r.device->CreateShaderResourceView(lAce.Get(), &ls2, cpuAt(big.Get(), 1400 + k));
                        // (the tail's texture: L, a room; then LX, one outside the room: a texture of ours for it)
                        ID3D12Resource* tailTex = lAce.Get();
                        D3D12_CPU_DESCRIPTOR_HANDLE tailRtv = lAceRtv;
                        UINT tailTable = 1400;
                        auto tailArmed = [&]() {  // the trigger, the tonemap into L, the copy: one list
                            begin(tonemapPso.Get());
                            D3D12_RESOURCE_BARRIER b3[3] = {};
                            b3[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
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
                            const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                            r.list->OMSetRenderTargets(1, &tailRtv, FALSE, nullptr);
                            r.list->RSSetViewports(1, &whole);
                            r.list->RSSetScissorRects(1, &sc);
                            r.list->SetGraphicsRootSignature(gRoot.Get());
                            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(600));
                            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                            r.list->DrawInstanced(3, 1, 0, 0);
                            D3D12_RESOURCE_BARRIER lb{};
                            lb.Transition = {tailTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                             D3D12_RESOURCE_STATE_RENDER_TARGET,
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(1, &lb);
                            r.list->SetPipelineState(copyPso2.Get());
                            r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(tailTable));
                            r.list->DrawInstanced(3, 1, 0, 0);
                            std::swap(lb.Transition.StateBefore, lb.Transition.StateAfter);
                            r.list->ResourceBarrier(1, &lb);
                            for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                            r.list->ResourceBarrier(3, b3);
                            run();
                        };
                        auto frameTail = [&]() {
                            record(true);
                            velocityPass();
                            if (afterVelocity) afterVelocity();
                            keptB(100);
                            unseenC();
                            tailArmed();
                            mv::frame_from(g, 1.0, 0);
                        };
                        auto cornerDiff = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                            int corner = 0, rest = 0;
                            for (UINT y = 0; y < areaH && !a.empty() && !b.empty(); ++y)
                                for (UINT x = 0; x < areaW; ++x) {
                                    const bool c4 = x % (areaW / 2) < 4 && y < 4;
                                    for (int c = 0; c < 3; ++c) {
                                        const bool differs =
                                            std::abs(int(a[y * 512 + x * 4 + c]) - int(b[y * 512 + x * 4 + c])) > 2;
                                        (c4 ? corner : rest) += differs ? 1 : 0;
                                    }
                                }
                            return std::make_pair(corner, rest);
                        };
                        mv::deferred_tail_off(true);  // (control first: the AA's mark never reaches the image)
                        for (int fr = 0; fr < 4; ++fr) frameTail();
                        const std::vector<uint8_t> tailCtlImg = focusImg();
                        tailCtlMarked = tailCtlImg.empty() ? -1 : cornerDiff(tailCtlImg, plainImg).first;
                        mv::deferred_tail_off(false);
                        for (int fr = 0; fr < 2; ++fr) frameTail();  // (the tail captured from the next frame)
                        for (int fr = 0; fr < 4; ++fr) {
                            frameTail();
                            const std::vector<uint8_t> tailImg = focusImg();
                            const auto d = cornerDiff(tailImg, tailCtlImg);
                            tailMarked += !tailImg.empty() && !tailCtlImg.empty() && d.first >= 4 * 4 * 2 ? 1 : 0;
                            tailRest = std::max(tailRest, d.second);
                        }
                        // LX outside the room: the tonemap made again into ours, drawn again in our deferred list.
                        ComPtr<ID3D12Resource> lAceX;
                        mv::set_touch(false, true);  // (the game's, made while rooms are off: outside the room)
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld2,
                                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                          IID_PPV_ARGS(&lAceX));
                        mv::set_touch(true, true);
                        ComPtr<ID3D12DescriptorHeap> lxh;
                        r.device->CreateDescriptorHeap(&lhd2, IID_PPV_ARGS(&lxh));
                        r.device->CreateRenderTargetView(lAceX.Get(), &lv2, lxh->GetCPUDescriptorHandleForHeapStart());
                        for (UINT k = 0; k < 3; ++k)
                            r.device->CreateShaderResourceView(lAceX.Get(), &ls2, cpuAt(big.Get(), 1410 + k));
                        tailTex = lAceX.Get();
                        tailRtv = lxh->GetCPUDescriptorHandleForHeapStart();
                        tailTable = 1410;
                        oursOutside = !mv::is_room(lAceX.Get());
                        mv::deferred_tail_off(true);  // (control first)
                        for (int fr = 0; fr < 4; ++fr) frameTail();
                        const std::vector<uint8_t> oursCtlImg = focusImg();
                        oursCtlMarked = oursCtlImg.empty() ? -1 : cornerDiff(oursCtlImg, plainImg).first;
                        mv::deferred_tail_off(false);
                        for (int fr = 0; fr < 2; ++fr) frameTail();
                        for (int fr = 0; fr < 4; ++fr) {
                            frameTail();
                            const std::vector<uint8_t> img2 = focusImg();
                            const auto d = cornerDiff(img2, oursCtlImg);
                            oursMarked += !img2.empty() && !oursCtlImg.empty() && d.first >= 4 * 4 * 2 ? 1 : 0;
                            oursRest = std::max(oursRest, d.second);
                        }
                    }
                    const bool oursAaOk =
                        oursOutside && oursMarked == 4 && oursRest == 0 && errors("ace fixture tail ours") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail ours: the tonemap's target outside the "
                        "room=%d, the AA's mark through ours drawn again in our deferred list, frames marked %d of 4, "
                        "other texels changed %d -> %s\n",
                        oursOutside ? 1 : 0, oursMarked, oursRest, oursAaOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail ours control: the tail not drawn again "
                        "there, marked texels %d -> %s\n",
                        oursCtlMarked, oursCtlMarked == 0 ? "FAIL as it must" : "CHECK (marked anyway)");
                    check(
                        oursAaOk && oursCtlMarked == 0,
                        "focus aa with a display tail outside the room: ours drawn again after the AA in our deferred "
                        "list carries the AA into the focus image; drawn once (before it), it can't");
                    const bool tailAaOk = tailMarked == 4 && tailRest == 0 && errors("ace fixture tail") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail: the AA's mark through the tail drawn "
                        "again in our deferred list, frames marked %d of 4, other texels changed %d -> %s\n",
                        tailMarked, tailRest, tailAaOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail control: the tail not drawn again "
                        "there, marked texels %d -> %s\n",
                        tailCtlMarked, tailCtlMarked == 0 ? "FAIL as it must" : "CHECK (marked anyway)");
                    check(tailAaOk && tailCtlMarked == 0,
                          "focus aa with a display tail: the tail's passes drawn again after the AA in our deferred "
                          "list carry the AA into the focus image; drawn once (before it), they can't");
                    // ACE's lensDirt: the final pass also reads a read-only texture made where the core didn't see it
                    // and never moved by a barrier (made in COMMON: promoted implicitly; or made in a read state).
                    // Our deferred list reads it as it is (no barrier), as the game's pass did: the final pass drawn
                    // again there, no debug error. Control: the same with ALLOW_RENDER_TARGET (a state the core can't
                    // know): refused, as before.
                    int asIsDone[2] = {}, rtDone = 0;
                    {
                        D3D12_RESOURCE_DESC dd = colour->GetDesc();
                        dd.Width = 7, dd.Height = 5;  // (no veil level: read as it is by the redraw in the game's list)
                        dd.MipLevels = 1;
                        dd.DepthOrArraySize = 1;
                        dd.Flags = D3D12_RESOURCE_FLAG_NONE;
                        ComPtr<ID3D12Resource> dirt[3];
                        {
                            const mv::OwnScope own;  // (made where the core doesn't see it, as ACE's lensDirt)
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd,
                                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                              IID_PPV_ARGS(&dirt[0]));
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd,
                                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                              IID_PPV_ARGS(&dirt[1]));
                            dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd,
                                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                              IID_PPV_ARGS(&dirt[2]));
                        }
                        for (UINT k = 0; k < 3; ++k) {  // tables 1500, 1510, 1520: C, dirt k, the exposure
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1500 + 10 * k), cpuAt(stage.Get(), 7),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            r.device->CreateShaderResourceView(dirt[k].Get(), &sv2, cpuAt(stage.Get(), 10 + k));
                            r.device->CopyDescriptorsSimple(
                                1, cpuAt(big.Get(), 1501 + 10 * k), cpuAt(stage.Get(), 10 + k),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (as a game does)
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1502 + 10 * k), cpuAt(stage.Get(), 2),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                        auto doneWith = [&](UINT k) {
                            finalTable = 1500 + 10 * k;
                            frameAce(true);  // (its reads learned)
                            uint64_t a0 = 0, d0 = 0, x0 = 0, a1 = 0, d1 = 0, x1 = 0;
                            mv::deferred_counts(a0, d0, x0);
                            for (int fr = 0; fr < 4; ++fr) frameAce(true);
                            mv::deferred_counts(a1, d1, x1);
                            finalTable = 600;
                            std::printf(
                                "  (read-only variant %u: deferred lists %llu, drawn again %llu, refused %llu; "
                                "read as it is lines %d)\n",
                                k, static_cast<unsigned long long>(a1 - a0), static_cast<unsigned long long>(d1 - d0),
                                static_cast<unsigned long long>(x1 - x0), log_count("read as it is (made"));
                            return static_cast<int>(d1 - d0);
                        };
                        asIsDone[0] = doneWith(0);
                        asIsDone[1] = doneWith(1);
                        rtDone = doneWith(2);
                        frameAce(true);
                    }
                    const bool asIsOk = asIsDone[0] == 4 && asIsDone[1] == 4 && errors("read as it is") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa read-only texture: made unseen and never barriered, read by "
                        "the final pass: drawn again in our deferred list %d of 4 (made in COMMON), %d of 4 (made in "
                        "PIXEL_SHADER_RESOURCE), debug errors 0 -> %s\n",
                        asIsDone[0], asIsDone[1], asIsOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate focus aa read-only texture control: the same with ALLOW_RENDER_TARGET, "
                        "drawn again %d of 4 -> %s\n",
                        rtDone, rtDone == 0 ? "FAIL as it must" : "CHECK (read as it is)");
                    check(asIsOk && rtDone == 0,
                          "focus aa: a read-only texture the game's final pass reads with no barrier in the submission "
                          "is read as it is by our deferred redraw; a writable one stays refused");
                    mv::deferred_counts(fl1, ff1, fx1);
                    std::printf(
                        "  (ace fixture: deferred lists %llu, final pass drawn again %llu, refused %llu; in the "
                        "game's list %llu; post source %d)\n",
                        static_cast<unsigned long long>(fl1 - fl0), static_cast<unsigned long long>(ff1 - ff0),
                        static_cast<unsigned long long>(fx1 - fx0),
                        static_cast<unsigned long long>(mv::final_passes() - finals0), mv::post_source());
                    const bool fixtureOk = framesOk == kFixtureFrames && flipOk && oldWrong && variantsOk && boxOk &&
                                           camOk && errors("ace fixture") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture: frames_ok=%d of %d; image: mark_missing=%d "
                        "rest_changed=%d; inputs: colour_was_M=%d (last %.2f); vectors_wrong=%d (last %.3f,%.3f want "
                        "%.3f,%.3f focus px); jitter_wrong=%d (last %.4f,%.4f told %.4f,%.4f x density %.2f); "
                        "exposure_wrong=%d (last %.3f, %d calls with it) -> %s\n",
                        framesOk, kFixtureFrames, markBad, restBad, colourBad, lastColour[0], mvBad, lastMv[0],
                        lastMv[1], wantMv[0], wantMv[1], jitterBad, seen.jitter[0], seen.jitter[1], told[0], told[1],
                        seen.density[0], expoBad, lastExpo, seen.withExposure,
                        fixtureOk ? "PASS" : "CHECK (see the counts)");
                    // ---- Focus quality (step 2, the full-size output): the focus views drawn at 50% (32 of 64 a
                    // view) in focus textures, the mod's upscaler (a stub writing a known pattern at the output's
                    // size) in our deferred list, the final pass (as ACE's: the scene colour at TEXCOORD) drawn again
                    // from our output texture at the full 64. Its focus image equal to the pattern laid out per eye,
                    // and to the same frame at DLAA (64 drawn, no upscale): byte for byte within 1. Control: the
                    // deferred redraw reading the scene copy (the drawn size): not the pattern.
                    {
                        constexpr char kUpVs[] = R"(
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.p = float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.uv = p;
    return o;
})";
                        constexpr char kUpPs[] = R"(
Texture2D<float4> A : register(t0);
SamplerState lin : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return float4(A.SampleLevel(lin, uv, 0).xyz, 1);
})";
                        mv::set_focus_textures(true);  // (before the pipeline: its pixel shader kept for the guard)
                        mv::focus_textures_settle_ms(0);
                        const auto uvs = dxil::compile_hlsl(kUpVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &verr);
                        const auto upPs = dxil::compile_hlsl(kUpPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &verr);
                        D3D12_GRAPHICS_PIPELINE_STATE_DESC upd = tp;
                        upd.VS = {uvs.data(), uvs.size()};
                        upd.PS = {upPs.data(), upPs.size()};
                        ComPtr<ID3D12PipelineState> upPso;
                        r.device->CreateGraphicsPipelineState(&upd, IID_PPV_ARGS(&upPso));
                        // table 720: t0 the scene colour, t1 and t2 the exposure (not read)
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 720), cpuAt(stage.Get(), 0),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        for (UINT k = 1; k < 3; ++k)
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 720 + k), cpuAt(stage.Get(), 2),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        // the pattern: R x%64/64, G y%64/64, B 0.25 or 0.75 by x < 32, in halves (exact)
                        auto halfOf = [](float f) -> uint16_t {
                            if (f == 0.0f) return 0;
                            int e = 0;
                            const float m = std::frexp(f, &e);
                            return static_cast<uint16_t>((e - 1 + 15) << 10 |
                                                         static_cast<uint16_t>(std::lround((m * 2 - 1) * 1024)));
                        };
                        auto patAt = [](UINT x, UINT y, int c) {
                            return c == 0 ? float(x % 64) / 64 : c == 1 ? float(y % 64) / 64 : x < 32 ? 0.25f : 0.75f;
                        };
                        const bool wide = colour->GetDesc().Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                                          colour->GetDesc().Format == DXGI_FORMAT_R32G32B32A32_TYPELESS;
                        ComPtr<ID3D12Resource> pattern = make_filled(  // (the scene colour's format: the output's)
                            r, wide ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, 256, 256,
                            wide ? 16 : 8, [&](UINT x, UINT y, uint8_t* t) {
                                if (wide) {
                                    const float v[4] = {patAt(x, y, 0), patAt(x, y, 1), patAt(x, y, 2), 1.0f};
                                    std::memcpy(t, v, 16);
                                    return;
                                }
                                const uint16_t v[4] = {halfOf(patAt(x, y, 0)), halfOf(patAt(x, y, 1)),
                                                       halfOf(patAt(x, y, 2)), halfOf(1.0f)};
                                std::memcpy(t, v, 8);
                            });
                        struct Pat {
                            ID3D12Resource* pattern = nullptr;
                            int calls = 0;
                            uint32_t w = 0, h = 0, ow = 0, oh = 0;
                            bool declineEye1 = false;
                        } pat{pattern.Get()};
                        const auto patUp = [](void* context, const mv::FocusUpscale& u) -> bool {
                            auto* p = static_cast<Pat*>(context);
                            const uint32_t ow = u.outWidth ? u.outWidth : u.width,
                                           oh = u.outHeight ? u.outHeight : u.height;
                            if (!u.list || !u.output || ow > 256 || oh > 256) return false;
                            if (p->declineEye1 && u.eye == 1) return false;
                            D3D12_RESOURCE_BARRIER b[2] = {};
                            b[0].Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_COPY_DEST};
                            b[1].Transition = {p->pattern, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                               D3D12_RESOURCE_STATE_COPY_SOURCE};
                            u.list->ResourceBarrier(2, b);
                            D3D12_TEXTURE_COPY_LOCATION to{u.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                                from{p->pattern, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                            const D3D12_BOX box{0, 0, 0, ow, oh, 1};
                            u.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
                            for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                            u.list->ResourceBarrier(2, b);
                            ++p->calls;
                            p->w = u.width, p->h = u.height, p->ow = ow, p->oh = oh;
                            return true;
                        };
                        mv::set_focus_upscaler(patUp, &pat);
                        bool upArm = true;      // (false: no trigger, as with ACE's own FSR)
                        auto finalUp = [&]() {  // F as ACE's tonemap: the scene colour at TEXCOORD, the trigger armed
                            begin(upPso.Get());
                            D3D12_RESOURCE_BARRIER b2[2] = {};
                            b2[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            b2[1].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(2, b2);
                            for (int e = 0; upArm && e < 2; ++e) {
                                mv::FocusAaInputs in;
                                in.list = r.list.Get();
                                in.eye = e;
                                in.colour = colour.Get();
                                in.depth = armDepth;
                                in.motion = velRoom.Get();
                                in.gameOutput = colour.Get();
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
                            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(720));
                            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                            r.list->DrawInstanced(3, 1, 0, 0);
                            for (auto& x : b2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                            r.list->ResourceBarrier(2, b2);
                            run();
                        };
                        auto frameUp = [&](float share) {
                            g.renderScale = share;
                            record(true);
                            velocityPass();
                            if (afterVelocity) afterVelocity();  // (the packing pass, when the fixture runs one)
                            finalUp();
                            mv::frame_from(g, 2.0, 0);  // (64 a view: the eye's whole width)
                        };
                        // The image: its size, its pixels against the pattern per eye (out x out a view).
                        struct Img {
                            UINT w = 0, h = 0;
                            std::vector<uint8_t> q;
                        };
                        auto imgNow = [&]() {
                            Img out;
                            ID3D12Resource* img = nullptr;
                            D3D12_RESOURCE_STATES st{};
                            if (!mv::debug_image(img, st) || !img || img->GetDesc().Width > 128) return out;
                            out.w = UINT(img->GetDesc().Width), out.h = img->GetDesc().Height;
                            out.q = bytes8(img, st, out.w, out.h, img->GetDesc().Format);
                            return out;
                        };
                        auto patWrong = [&](const Img& im) {
                            if (im.q.empty()) return -1;
                            const UINT ow = im.w / 2;
                            int n = 0;
                            for (UINT y = 0; y < im.h; ++y)
                                for (UINT x = 0; x < im.w; ++x)
                                    for (int c = 0; c < 3; ++c)
                                        n += close_to(im.q[y * 512 + x * 4 + c] / 255.0, srgb(patAt(x % ow, y, c)),
                                                      2.5 / 255)
                                                 ? 0
                                                 : 1;
                            return n;
                        };
                        auto apart = [](const Img& a, const Img& b) {  // (bytes more than 1 apart; -1: sizes differ)
                            if (a.w != b.w || a.h != b.h || a.q.empty()) return -1;
                            int n = 0;
                            for (UINT y = 0; y < a.h; ++y)
                                for (UINT x = 0; x < a.w * 4; ++x)
                                    n += std::abs(int(a.q[y * 512 + x]) - int(b.q[y * 512 + x])) > 1 ? 1 : 0;
                            return n;
                        };
                        (void)errors("focus quality output before");
                        for (int i = 0; i < 6; ++i) frameUp(1.0f);
                        const Img dlaa = imgNow();
                        const int dlaaWrong = patWrong(dlaa);
                        uint32_t upW0 = 0, upH0 = 0;
                        mv::focus_upscale_texture_size(upW0, upH0);
                        // (a session starts at DLAA: both eyes' focus AA a second first, then below it)
                        for (int i = 0; i < 2; ++i) frameUp(0.5f);
                        mv::Geometry settling;
                        mv::geometry_latest(settling);
                        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
                        for (int i = 0; i < 4; ++i) frameUp(0.5f);
                        const Img half = imgNow();
                        const int halfWrong = patWrong(half), halfApart = apart(half, dlaa);
                        uint32_t upW = 0, upH = 0;
                        mv::focus_upscale_texture_size(upW, upH);
                        const Pat seenHalf = pat;
                        const std::string upLine = log_last("focus upscale: our output texture");
                        const std::string redrawLine = log_last("focus upscale: deferred: the final pass drawn again");
                        const int upErr = errors("focus quality output");
                        mv::focus_upscale_scene_for_tests(true);  // (control: the scene copy read in its place)
                        for (int i = 0; i < 2; ++i) frameUp(0.5f);
                        const Img ctl = imgNow();
                        const int ctlWrong = patWrong(ctl);
                        mv::focus_upscale_scene_for_tests(false);
                        // ---- Every mode at a focus that fits the eye (64 a view, the eye's whole width): below DLAA
                        // the focus textures are made though slice 1 would hold it, and the mode runs at its drawn
                        // size (or says why not: too small). Changed below DLAA, so the gate takes no new step down.
                        // Control: focus textures off: the mode never runs (the check sees a mode that can't).
                        std::string modesSeen;
                        int modesOk = 0;
                        for (const float s : {0.77f, 0.67f, 0.58f, 0.5f}) {
                            for (int i = 0; i < 2; ++i) frameUp(s);
                            std::this_thread::sleep_for(std::chrono::milliseconds(700));
                            for (int i = 0; i < 4; ++i) frameUp(s);
                            const mv::UpscaleState st = mv::focus_upscale_state();
                            uint32_t mw = 0, mh = 0;
                            mv::focus_drawn_size(64, 64, s, mw, mh);
                            const bool notMode = mv::focus_share_too_small(64, 64, s) != nullptr;
                            const bool ok = notMode ? st.off == mv::UpscaleOff::kTooSmall
                                                  : st.off == mv::UpscaleOff::kNone && st.drawnW == mw &&
                                                        st.drawnH == mh && st.outW == 64 && pat.w == mw && pat.ow == 64;
                            modesOk += ok ? 1 : 0;
                            modesSeen += std::to_string(int(s * 100 + 0.5f)) + "%: off=" +
                                         std::to_string(static_cast<int>(st.off)) + " drawn " +
                                         std::to_string(st.drawnW) + "x" + std::to_string(st.drawnH) + " out " +
                                         std::to_string(st.outW) + (notMode ? " (too small here)" : "") + "; ";
                        }
                        mv::set_focus_textures(false);
                        for (int i = 0; i < 2; ++i) frameUp(0.5f);
                        std::this_thread::sleep_for(std::chrono::milliseconds(700));
                        for (int i = 0; i < 4; ++i) frameUp(0.5f);
                        const mv::UpscaleState modesCtl = mv::focus_upscale_state();
                        mv::set_focus_textures(true);
                        for (int i = 0; i < 2; ++i) frameUp(0.5f);
                        std::this_thread::sleep_for(std::chrono::milliseconds(700));
                        for (int i = 0; i < 4; ++i) frameUp(0.5f);
                        const int modesErr = errors("focus quality every mode");
                        std::printf("d3d12 multiview gate focus quality every mode: a focus that fits the eye: %s%d of "
                                    "4 as they must; errors=%d -> %s\n",
                                    modesSeen.c_str(), modesOk, modesErr,
                                    modesOk == 4 && modesErr == 0 ? "PASS" : "CHECK (see the numbers)");
                        std::printf("d3d12 multiview gate focus quality every mode control: focus textures off: off=%d "
                                    "(%d: textures off) -> %s\n",
                                    static_cast<int>(modesCtl.off), static_cast<int>(mv::UpscaleOff::kTexturesOff),
                                    modesCtl.off == mv::UpscaleOff::kTexturesOff ? "FAIL as it must" : "CHECK");
                        check(modesOk == 4 && modesErr == 0 && modesCtl.off == mv::UpscaleOff::kTexturesOff,
                              "focus quality: every mode runs at a focus that fits the eye (its focus textures made)");
                        // ---- Video memory short at a set's size change (forced): the old set let go first, the
                        // last good image held while the GPU finishes with it (no image published), then the new set
                        // and a correct image; bounded. With room (forced): today's order, nothing held. Control:
                        // the hold off: images published from the capped views drawn meanwhile.
                        auto dropRun = [&](float to, int mode, bool holdOff, uint64_t& heldSerials, int& waitFrames,
                                           bool& everWaited) {
                            mv::focus_textures_memory_for_tests(mode, holdOff);
                            for (int i = 0; i < 2; ++i) frameUp(to);
                            std::this_thread::sleep_for(std::chrono::milliseconds(650));
                            frameUp(to);  // (the plan settled: the change starts here)
                            everWaited = mv::focus_textures_drop_waiting();
                            (void)imgNow();
                            const uint64_t serial0 = mv::debug_serial();
                            for (int i = 0; i < 3; ++i) frameUp(to);
                            (void)imgNow();
                            heldSerials = mv::debug_serial() - serial0;
                            waitFrames = 4;
                            while (mv::focus_textures_drop_waiting() && waitFrames < 80) frameUp(to), ++waitFrames;
                            for (int i = 0; i < 4; ++i) frameUp(to);
                            mv::focus_textures_memory_for_tests(0, false);
                        };
                        uint64_t dropSerials = 0, ctlSerials = 0, roomSerials = 0;
                        int dropFrames = 0, ctlFrames = 0, roomFrames = 0;
                        bool dropWaited = false, ctlWaited = false, roomWaited = false;
                        dropRun(0.67f, 1, false, dropSerials, dropFrames, dropWaited);
                        const Img dropImg = imgNow();
                        const int dropWrong = patWrong(dropImg);
                        const mv::UpscaleState dropState = mv::focus_upscale_state();
                        const std::string dropLine = log_last("focus textures: memory short: size change");
                        const int dropErr = errors("focus textures drop first");
                        dropRun(0.5f, 1, true, ctlSerials, ctlFrames, ctlWaited);
                        (void)errors("focus textures drop first control");
                        dropRun(0.58f, 2, false, roomSerials, roomFrames, roomWaited);
                        const int roomErr = errors("focus textures drop first room");
                        const bool dropOk = dropWaited && dropSerials == 0 && dropFrames < 80 && dropWrong == 0 &&
                                            dropImg.w == 128 && dropImg.h == 64 && dropState.off == mv::UpscaleOff::kNone &&
                                            dropState.drawnW == 42 &&
                                            dropLine.find("done, the new set made") != std::string::npos &&
                                            dropErr == 0;
                        const bool roomOk = !roomWaited && roomSerials > 0 && roomErr == 0;
                        std::printf(
                            "d3d12 multiview gate focus textures drop first: memory short, 32 -> 42 a view: waited=%d, "
                            "images published while it waited %llu, done after %d frames; image %ux%u "
                            "pattern_wrong=%d, drawn %u (off=%d); errors=%d -> %s\n",
                            dropWaited, static_cast<unsigned long long>(dropSerials), dropFrames, dropImg.w,
                            dropImg.h, dropWrong, dropState.drawnW, static_cast<int>(dropState.off), dropErr,
                            dropOk ? "PASS" : "CHECK (see the numbers)");
                        std::printf("     log: %s\n", dropLine.c_str());
                        std::printf(
                            "d3d12 multiview gate focus textures drop first control: the hold off: %llu image(s) "
                            "published from the capped views while it waited (waited=%d) -> %s\n",
                            static_cast<unsigned long long>(ctlSerials), ctlWaited,
                            ctlWaited && ctlSerials > 0 ? "FAIL as it must" : "CHECK");
                        std::printf(
                            "d3d12 multiview gate focus textures drop first room: memory with room, 42 -> 36 a view: "
                            "waited=%d, images published %llu; errors=%d -> %s\n",
                            roomWaited, static_cast<unsigned long long>(roomSerials), roomErr,
                            roomOk ? "PASS" : "CHECK");
                        check(dropOk && roomOk && ctlWaited && ctlSerials > 0,
                              "focus textures: with memory short the old set goes first, the image held meanwhile "
                              "and right after; with room, today's order");
                        for (int i = 0; i < 2; ++i) frameUp(0.5f);
                        std::this_thread::sleep_for(std::chrono::milliseconds(650));
                        for (int i = 0; i < 4; ++i) frameUp(0.5f);
                        for (int i = 0; i < 4; ++i) frameUp(1.0f);
                        uint32_t upW1 = 0, upH1 = 0;
                        mv::focus_upscale_texture_size(upW1, upH1);
                        const bool upOk = dlaaWrong == 0 && halfWrong == 0 && halfApart == 0 && half.w == 128 &&
                                          half.h == 64 && upW0 == 0 && upW == 128 && upH == 64 && upW1 == 0 &&
                                          seenHalf.w == 32 && seenHalf.ow == 64 && seenHalf.oh == 64 &&
                                          !redrawLine.empty() && upErr == 0;
                        std::printf(
                            "d3d12 multiview gate focus quality output: DLAA image %ux%u pattern_wrong=%d output "
                            "texture=%ux%u; 50%% image %ux%u pattern_wrong=%d apart_from_DLAA=%d output texture=%ux%u "
                            "(upscaler given %ux%u -> %ux%u, %d calls); back at DLAA output texture=%ux%u; errors=%d "
                            "-> %s\n",
                            dlaa.w, dlaa.h, dlaaWrong, upW0, upH0, half.w, half.h, halfWrong, halfApart, upW, upH,
                            seenHalf.w, seenHalf.h, seenHalf.ow, seenHalf.oh, seenHalf.calls, upW1, upH1, upErr,
                            upOk ? "PASS" : "CHECK (see the numbers)");
                        std::printf("     log: %s\n     log: %s\n", upLine.c_str(), redrawLine.c_str());
                        std::printf("     log: %s\n", log_last("focus upscale: on:").c_str());
                        std::printf(
                            "d3d12 multiview gate focus quality output control: the deferred redraw from the scene "
                            "copy, pattern_wrong=%d -> %s\n",
                            ctlWrong, ctlWrong > 0 ? "FAIL as it must" : "CHECK (the pattern without our texture)");
                        check(upOk && ctlWrong > 0,
                              "focus quality: below DLAA the upscaler's output at the full size reaches the focus "
                              "image through our output texture, equal to DLAA's; the scene copy alone doesn't");
