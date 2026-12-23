// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Batched argument copies for ExecuteIndirect, a multisampled atlas's slice 1 resolve and region copies
// between room textures.
        // Batched argument copies (ace_multiview_ei_batch): 24 ExecuteIndirects in one list from one argument and
        // count buffer (2 commands at most each, counts 1 or 2, each command its own shift), the second half's
        // arguments copied over between the 12th and the 13th (a copy the hooks don't see, its barriers they do), an
        // unrelated barrier after the 6th. Batched and one copy each must draw the same images, bit for bit.
        {
            constexpr UINT kEis = 24, kEiBytes = 96, kHalf = kEis / 2;
            constexpr UINT kArgBytes = kEis * kEiBytes, kCountAt = kArgBytes;
            std::vector<uint8_t> first(kArgBytes + kEis * 4), second(kHalf * kEiBytes);
            auto put = [](uint8_t* at, float dx, float dy) {
                const float shift[4] = {dx, dy, 0, 0};
                const uint32_t drawArgs[4] = {4, 2, 0, 1};
                std::memcpy(at, shift, 16);
                std::memcpy(at + 16, drawArgs, 16);
            };
            for (UINT i = 0; i < kEis; ++i)
                for (UINT c = 0; c < 2; ++c) {
                    const float dx = (float((i * 7 + c * 3) % 5) - 2) * 0.2f, dy = (float((i * 3 + c) % 5) - 2) * 0.2f;
                    put(&first[i * kEiBytes + c * 48], dx, dy);
                    if (i >= kHalf) put(&second[(i - kHalf) * kEiBytes + c * 48], -dy + 0.1f, dx - 0.1f);
                }
            for (UINT i = 0; i < kEis; ++i) {
                const uint32_t n = i % 3 == 0 ? 1 : 2;
                std::memcpy(&first[kCountAt + i * 4], &n, 4);
            }
            ComPtr<ID3D12Resource> upFirst, upSecond, margs, mcnt;
            auto upload = [&](const std::vector<uint8_t>& bytes, ComPtr<ID3D12Resource>& out) {
                D3D12_RESOURCE_DESC d = bd;
                d.Width = bytes.size();
                r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&out));
                void* q = nullptr;
                out->Map(0, nullptr, &q);
                std::memcpy(q, bytes.data(), bytes.size());
                out->Unmap(0, nullptr);
            };
            upload(first, upFirst);
            upload(second, upSecond);
            D3D12_RESOURCE_DESC md = bd;
            md.Width = 4096;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&margs));
            md.Width = 256;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&mcnt));
            auto many = [&]() {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), ipso.Get());
                auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                    r.list->ResourceBarrier(1, &b);
                };
                move(margs.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                move(mcnt.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                r.list->CopyBufferRegion(margs.Get(), 0, upFirst.Get(), 0, kArgBytes);
                r.list->CopyBufferRegion(mcnt.Get(), 0, upFirst.Get(), kCountAt, kEis * 4);
                move(margs.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                move(mcnt.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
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
                for (UINT i = 0; i < kEis; ++i) {
                    if (i == 6) {  // (a barrier of another buffer, nothing made readable as arguments: the run goes on)
                        move(scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        move(scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    if (i == kHalf) {  // the game writes the next ExecuteIndirects' arguments mid-list
                        move(margs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(margs.Get(), kHalf * kEiBytes, upSecond.Get(), 0, kHalf * kEiBytes);
                        move(margs.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    }
                    r.list->ExecuteIndirect(sig.Get(), 2, margs.Get(), i * kEiBytes, mcnt.Get(), i * 4);
                }
                move(margs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
                move(mcnt.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            struct Shot {
                std::vector<float> s0, s1;
                mv::EiCounts used;
                int errors = 0;
                int drawn = 0;
            };
            auto shoot = [&](bool batch, bool cuts, const char* when) {
                mv::set_ei_batch(batch, cuts);
                const mv::EiCounts c0 = mv::ei_counts();
                many();
                const mv::EiCounts c1 = mv::ei_counts();
                Shot out;
                out.used = {c1.doubled - c0.doubled, c1.batches - c0.batches, c1.dispatches - c0.dispatches,
                            c1.barriers - c0.barriers};
                out.s0 = read_slice(r, colour.Get(), 0);
                out.s1 = read_slice(r, colour.Get(), 1);
                for (size_t i = 0; i < out.s0.size(); i += 4)
                    out.drawn += (out.s0[i] != -1.0f ? 1 : 0) + (out.s1[i] != -1.0f ? 1 : 0);
                out.errors = errors(when);
                return out;
            };
            const Shot single = shoot(false, true, "ei batch off");
            const Shot batched = shoot(true, true, "ei batch on");
            const Shot uncut = shoot(true, false, "ei batch without cuts");
            mv::set_ei_batch(true, true);
            auto same = [](const Shot& a, const Shot& b) {
                return a.s0.size() == b.s0.size() && a.s1.size() == b.s1.size() &&
                       std::memcmp(a.s0.data(), b.s0.data(), a.s0.size() * 4) == 0 &&
                       std::memcmp(a.s1.data(), b.s1.data(), a.s1.size() * 4) == 0;
            };
            auto differ = [](const Shot& a, const Shot& b) {
                int n = 0;
                for (size_t i = 0; i < a.s0.size() && i < b.s0.size(); ++i) n += a.s0[i] != b.s0[i] ? 1 : 0;
                for (size_t i = 0; i < a.s1.size() && i < b.s1.size(); ++i) n += a.s1[i] != b.s1[i] ? 1 : 0;
                return n;
            };
            const bool identical = same(batched, single);
            const bool okImages = identical && single.drawn > 0 && batched.used.doubled == kEis &&
                                  single.used.doubled == kEis && batched.errors == 0 && single.errors == 0 &&
                                  batched.used.batches == 2;
            std::printf(
                "d3d12 multiview gate F1 ei batch images: %u ExecuteIndirects, a write mid-list: batched vs one copy "
                "each identical=%d (%d values differ), pixels drawn=%d, doubled=%llu/%llu, batches=%llu, "
                "errors=%d/%d -> %s\n",
                kEis, identical ? 1 : 0, differ(batched, single), single.drawn,
                static_cast<unsigned long long>(batched.used.doubled),
                static_cast<unsigned long long>(single.used.doubled),
                static_cast<unsigned long long>(batched.used.batches), batched.errors, single.errors,
                okImages ? "PASS" : "CHECK (see the FAIL lines)");
            check(okImages,
                  "ei batch: 24 ExecuteIndirects with their arguments rewritten mid-list draw the same images batched "
                  "(2 runs: cut at the write) as copied one at a time, no debug layer error");
            const int uncutDiffer = differ(uncut, single);
            std::printf(
                "d3d12 multiview gate F1 ei batch images control: a run not cut at the write, %d values differ "
                "(batches=%llu) -> %s\n",
                uncutDiffer, static_cast<unsigned long long>(uncut.used.batches),
                uncutDiffer > 0 ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
            check(uncutDiffer > 0, "ei batch control: a run carried past the write draws the stale arguments");
            // Our GPU work per ExecuteIndirect: batched, one dispatch and its barriers a run; one copy each: a dispatch
            // and its barrier pairs each.
            auto per = [](uint64_t n, uint64_t eis) { return eis ? double(n) / double(eis) : 0.0; };
            const double onDispatch = per(batched.used.dispatches, batched.used.doubled),
                         onBarriers = per(batched.used.barriers, batched.used.doubled),
                         offDispatch = per(single.used.dispatches, single.used.doubled),
                         offBarriers = per(single.used.barriers, single.used.doubled);
            const bool cheap = batched.used.doubled == kEis && onDispatch <= 0.1 && onBarriers <= 0.5;
            std::printf(
                "d3d12 multiview gate F1 ei batch cost: per ExecuteIndirect %.3f dispatches, %.3f barriers of ours "
                "(%llu and %llu for %llu) -> %s\n",
                onDispatch, onBarriers, static_cast<unsigned long long>(batched.used.dispatches),
                static_cast<unsigned long long>(batched.used.barriers),
                static_cast<unsigned long long>(batched.used.doubled), cheap ? "PASS" : "CHECK (see the FAIL lines)");
            check(cheap, "ei batch: at most 0.1 dispatches and 0.5 barriers of ours per doubled ExecuteIndirect");
            const bool oldDear = single.used.doubled == kEis && !(offDispatch <= 0.1 && offBarriers <= 0.5);
            std::printf(
                "d3d12 multiview gate F1 ei batch cost control: one copy each, per ExecuteIndirect %.3f dispatches, "
                "%.3f barriers -> %s\n",
                offDispatch, offBarriers,
                oldDear ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
            check(oldDear,
                  "ei batch cost control: the old path's dispatch and barriers per ExecuteIndirect fail the bar");
        }
        mv::frame_from(g, 1.0, 0);
    }

    // MSAA: a multisampled atlas's slice 1 resolved for the debug image (F1b run 6 A2: skipped, the focus froze).
    {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{DXGI_FORMAT_R32G32B32A32_FLOAT, 4};
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qDepth{DXGI_FORMAT_D32_FLOAT, 4};
        const bool msaa =
            SUCCEEDED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) &&
            q.NumQualityLevels > 0 &&
            SUCCEEDED(
                r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qDepth, sizeof(qDepth))) &&
            qDepth.NumQualityLevels > 0;
        if (!msaa) {
            std::puts("note 4x MSAA of RGBA32F / D32 not offered here: the MSAA debug resolve skipped");
        } else {
            D3D12_RESOURCE_DESC md = colour->GetDesc();
            md.SampleDesc = {4, 0};
            ComPtr<ID3D12Resource> msColour, msDepth;
            const uint64_t rooms0 = mv::count(mv::kRoomTextures);
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&msColour));
            md.Format = DXGI_FORMAT_D32_FLOAT;
            md.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                              IID_PPV_ARGS(&msDepth));
            ComPtr<ID3D12DescriptorHeap> msRtv, msDsv;
            D3D12_DESCRIPTOR_HEAP_DESC h1{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&h1, IID_PPV_ARGS(&msRtv));
            h1.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            r.device->CreateDescriptorHeap(&h1, IID_PPV_ARGS(&msDsv));
            D3D12_RENDER_TARGET_VIEW_DESC mrv{};
            mrv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            mrv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            const D3D12_CPU_DESCRIPTOR_HANDLE mr = msRtv->GetCPUDescriptorHandleForHeapStart(),
                                              mdv = msDsv->GetCPUDescriptorHandleForHeapStart();
            r.device->CreateRenderTargetView(msColour.Get(), &mrv, mr);
            D3D12_DEPTH_STENCIL_VIEW_DESC mdd{};
            mdd.Format = DXGI_FORMAT_D32_FLOAT;
            mdd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            r.device->CreateDepthStencilView(msDepth.Get(), &mdd, mdv);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC mp = pd;
            mp.SampleDesc = {4, 0};
            ComPtr<ID3D12PipelineState> msPso;
            const uint64_t twins0 = mv::count(mv::kTwinsMade);
            r.device->CreateGraphicsPipelineState(&mp, IID_PPV_ARGS(&msPso));
            const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (mv::count(mv::kTwinsMade) == twins0 && std::chrono::steady_clock::now() < by)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            auto msRecord = [&]() {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), msPso.Get());
                const float clear[4] = {-1, -1, -1, -1};
                r.list->OMSetRenderTargets(1, &mr, FALSE, &mdv);
                r.list->ClearRenderTargetView(mr, clear, 0, nullptr);
                r.list->ClearDepthStencilView(mdv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                r.list->SetGraphicsRootSignature(root.Get());
                const float shift[4] = {};
                r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                r.list->RSSetScissorRects(2, sc);
                r.list->RSSetViewports(2, v);
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                r.list->IASetVertexBuffers(0, 1, &vbv);
                r.list->DrawInstanced(4, 2, 0, 0);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {msColour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                r.list->ResourceBarrier(1, &b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            msRecord();  // (its passes tallied, twice: the most drawn target is the next frame's debug source)
            msRecord();
            mv::frame_from(g, 1.0, 0);  // the debug source moves to the multisampled colour
            msRecord();
            ID3D12Resource* msImage = nullptr;
            D3D12_RESOURCE_STATES msState{};
            const uint64_t serial0 = mv::debug_serial();
            const bool answered = mv::debug_image(msImage, msState) && msImage && mv::debug_serial() > serial0;
            int differ = -1, lit = 0;
            if (answered) {  // its pixels against the single-sample image's (the same draw): edges may differ
                const UINT w = 2 * used.focusW, h = used.focusH, pitch = 256;
                const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                const D3D12_RESOURCE_DESC rbd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                              0,
                                              pitch * h,
                                              1,
                                              1,
                                              1,
                                              DXGI_FORMAT_UNKNOWN,
                                              {1, 0},
                                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                              D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> back;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&back));
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {msImage, 0, msState, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
                D3D12_TEXTURE_COPY_LOCATION src{msImage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                uint8_t* qd8 = nullptr;
                back->Map(0, nullptr, reinterpret_cast<void**>(&qd8));
                differ = 0;
                for (UINT y = 0; y < h; ++y)
                    for (UINT x = 0; x < w; ++x) {
                        const float* c = &focus[(y * kAtlasW + x) * 4];
                        const uint8_t* px = qd8 + y * pitch + x * 4;
                        auto tone = [](float v) { return std::sqrt(std::max(v, 0.0f) / (1 + std::max(v, 0.0f))); };
                        lit += c[0] > 0 ? 1 : 0;
                        differ += close_to(px[0] / 255.0, tone(c[0]), 1.5 / 255) ? 0 : 1;
                    }
                back->Unmap(0, nullptr);
            }
            // (a resolve averages edge pixels: up to a perimeter's worth may differ, the inside must match)
            const bool resolved = answered && lit > 0 && differ >= 0 && differ <= lit / 4 &&
                                  mv::count(mv::kRoomTextures) >= rooms0 + 2 && errors("msaa debug resolve") == 0;
            std::snprintf(what, sizeof(what),
                          "msaa: slice 1 of a 4x atlas resolved into the debug image (%d of %d lit pixels differ, "
                          "edges)",
                          differ, lit);
            check(resolved, what);
            std::printf("d3d12 multiview gate F1b msaa: resolved=%d differ=%d lit=%d -> %s\n", answered ? 1 : 0, differ,
                        lit, resolved ? "PASS" : "CHECK (see the FAIL lines)");
            // F1b post: the game's own resolve of its multisampled scene into a room texture resolves slice 1 too
            // (the post made on slice 1 reads it). Control: the stage off leaves slice 1 as cleared.
            {
                ComPtr<ID3D12Resource> resolved1;
                D3D12_RESOURCE_DESC sd = colour->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&resolved1));
                ComPtr<ID3D12DescriptorHeap> rh;
                D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                r.device->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rh));
                r.device->CreateRenderTargetView(resolved1.Get(), &rv, rh->GetCPUDescriptorHandleForHeapStart());
                auto resolveRecord = [&]() {
                    msRecord();
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    const float clear[4] = {-1, -1, -1, -1};
                    const D3D12_CPU_DESCRIPTOR_HANDLE h = rh->GetCPUDescriptorHandleForHeapStart();
                    r.list->ClearRenderTargetView(h, clear, 0, nullptr);
                    D3D12_RESOURCE_BARRIER rb[2] = {};
                    rb[0].Transition = {msColour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
                    rb[1].Transition = {resolved1.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST};
                    r.list->ResourceBarrier(2, rb);
                    r.list->ResolveSubresource(resolved1.Get(), 0, msColour.Get(), 0, DXGI_FORMAT_R32G32B32A32_FLOAT);
                    for (auto& x : rb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(2, rb);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    const std::vector<float> got = read_slice(r, resolved1.Get(), 1);
                    int off = 0;  // the inside of the focus views must match the single-sample draw (edges may not)
                    for (UINT y = 0; y < used.focusH; ++y)
                        for (UINT x = 0; x < 2 * used.focusW; ++x) {
                            const size_t i = (y * kAtlasW + x) * 4;
                            off += close_to(got[i], focus[i], 1e-3) ? 0 : 1;
                        }
                    return off;
                };
                {  // The resolve census (ace_multiview_resolve_census): off, nothing named (the control); on, this
                    // resolve of a 4x room into a room named once with its kinds and sample count, slice 1 as off.
                    constexpr char kNeedle[] = "resolve census: first: room ";
                    mv::set_resolve_census(false);
                    const int offWrong = resolveRecord();
                    const bool offNamed = !log_last_here(kNeedle).empty();
                    mv::set_resolve_census(true);
                    const int onWrong = resolveRecord();
                    const std::string line = log_last_here(kNeedle);
                    mv::set_resolve_census(false);
                    const bool named = line.find("4 samples") != std::string::npos &&
                                       line.find("-> room ") != std::string::npos &&
                                       line.find(", whole,") != std::string::npos;
                    const bool censusOk = named && onWrong == offWrong && errors("resolve census") == 0;
                    std::printf(
                        "d3d12 multiview gate msaa resolve census: named=%d (room -> room, 4 samples, whole), slice 1 "
                        "differs on %d / off %d -> %s\n",
                        named ? 1 : 0, onWrong, offWrong, censusOk ? "PASS" : "CHECK");
                    check(censusOk, "resolve census: a game's resolve named once, nothing it resolves changed");
                    std::printf("d3d12 multiview gate msaa resolve census control: the key off, named=%d -> %s\n",
                                offNamed ? 1 : 0, !offNamed ? "FAIL as it must" : "CHECK");
                    check(!offNamed, "resolve census: the control: off, no resolve is named");
                }
                mv::set_stages(mv::kStagePost, true);
                const uint64_t resolves0 = mv::count(mv::kSliceResolves);
                const int offOn = resolveRecord();
                const bool resolvesOk =
                    offOn <= lit / 4 && mv::count(mv::kSliceResolves) == resolves0 + 1 && errors("room resolve") == 0;
                mv::set_stages(0, true);
                const int offOff = resolveRecord();
                std::snprintf(what, sizeof(what),
                              "post: a resolve between two room textures resolves slice 1 too (%d of %d lit pixels "
                              "differ, edges)",
                              offOn, lit);
                check(resolvesOk, what);
                std::printf("d3d12 multiview gate F1b resolve: differ=%d lit=%d -> %s\n", offOn, lit,
                            resolvesOk ? "PASS" : "CHECK (see the FAIL lines)");
                std::printf("d3d12 multiview gate F1b resolve control: stage off, differ=%d -> %s\n", offOff,
                            offOff > lit / 4 ? "FAIL as it must" : "CHECK (the control passed)");
            }
            mv::frame_from(g, 1.0, 0);
        }
    }

    // Region copies between two room textures: slice 1 copied too (the game's whole-target copies carry the focus).
    {
        ComPtr<ID3D12Resource> copyTo;
        D3D12_RESOURCE_DESC cd2 = colour->GetDesc();
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&copyTo));
        const uint64_t copies0 = mv::count(mv::kSliceCopies);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER cb[2] = {};
        cb[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
        cb[1].Transition = {copyTo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_DEST};
        r.list->ResourceBarrier(2, cb);
        D3D12_TEXTURE_COPY_LOCATION to{copyTo.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);  // (subresource 0: slice 0, as a game asks)
        for (auto& x : cb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        r.list->ResourceBarrier(2, cb);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        const std::vector<float> a1 = read_slice(r, colour.Get(), 1), b1 = read_slice(r, copyTo.Get(), 1);
        check(a1 == b1 && mv::count(mv::kSliceCopies) == copies0 + 1 && errors("region copy") == 0,
              "region copy: a copy of a room texture's slice 0 into another's carries slice 1 too");
    }

