// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. The A/B switches, one-view pipelines, rooms and roots, plain and MSAA rooms with their memory, the room
// census and the one-viewport control.
    // The A/B switches: no second draw (slice 1 cleared only), then the room not bound (no four viewports: no stereo
    // pass seen), each draws the eyes as the game does.
    {
        const uint64_t doubled = mv::count(mv::kDoubledDraws), passes = mv::count(mv::kStereoPasses);
        mv::set_switches(false, true, false);
        record(true);
        const int wrongA = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used), eyesA = wrong_eyes();
        mv::set_switches(true, false, false);
        record(true);
        const int eyesB = wrong_eyes();
        const uint64_t passesB = mv::count(mv::kStereoPasses);
        mv::set_switches(true, true, true);
        std::snprintf(
            what, sizeof(what),
            "A/B: second draw off: no focus pass (%d focus pixels missing), eyes right (%d); room unbound: no stereo "
            "pass (%llu), eyes right (%d)",
            wrongA, eyesA, static_cast<unsigned long long>(passesB - passes - 1), eyesB);
        check(mv::count(mv::kDoubledDraws) == doubled && wrongA > 0 && eyesA == 0 && eyesB == 0 &&
                  passesB == passes + 1 && errors("A/B switches") == 0,
              what);
    }
    // The census: a pipeline whose vertex shader isn't a stereo one, drawn in a stereo pass, counted as such.
    {
        const auto vs1 = dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
        one.VS = {vs1.data(), vs1.size()};
        ComPtr<ID3D12PipelineState> onePso;
        r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&onePso));
        const uint64_t before = mv::count(mv::kNoTwinNotStereoVs);
        ComPtr<ID3D12PipelineState> keep = pso;
        pso = onePso;
        record(true);
        pso = keep;
        check(onePso && mv::count(mv::kNoTwinNotStereoVs) == before + 1 && errors("census") == 0,
              "census: a one-view pipeline's draw in a stereo pass counted (not a stereo vertex shader)");
        mv::set_switches(true, true, false);
    }

    // The bisect switches: without second slices an atlas texture is made as asked; without the root append a root
    // signature too; a pipeline with a cached blob made for another desc is counted refused.
    {
        const uint64_t rooms0 = mv::count(mv::kRoomTextures), roots0 = mv::count(mv::kRootsAppended);
        mv::set_touch(false, false);
        D3D12_RESOURCE_DESC plain = td;
        plain.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        plain.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> asMade;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&asMade));
        ComPtr<ID3D12RootSignature> rootAsMade;
        r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&rootAsMade));
        mv::set_touch(true, true);
        check(asMade && rootAsMade && mv::count(mv::kRoomTextures) == rooms0 &&
                  mv::count(mv::kRootsAppended) == roots0 && errors("bisect switches") == 0,
              "bisect: rooms and root off: the atlas texture and the root signature made as asked");
        const uint8_t junk[64] = {1, 2, 3};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC cached = pd;
        cached.CachedPSO = {junk, sizeof(junk)};
        ComPtr<ID3D12PipelineState> refused;
        const HRESULT hr = r.device->CreateGraphicsPipelineState(&cached, IID_PPV_ARGS(&refused));
        errors("cached blob (expected)");
        check(FAILED(hr) && mv::count(mv::kCachedGiven) >= 1 && mv::count(mv::kCachedRefused) >= 1,
              "census: a pipeline's cached blob made for another desc counted refused");
    }

    // The memory guard: an atlas texture whose second slice wouldn't fit under the guard is made as the game asked (one
    // slice, no room); with room under it (the control) the same texture gets its room.
    {
        D3D12_RESOURCE_DESC plain = td;
        plain.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        plain.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        constexpr uint64_t kMB = 1ull << 20;
        const uint64_t rooms0 = mv::count(mv::kRoomTextures), refused0 = mv::vram_refused();
        mv::set_vram_guard_rooms(true);              // (the guard as before: rooms left out too)
        mv::vram_test(8500 * kMB - 1, 10000 * kMB);  // a byte under the 85% guard: no slice fits
        ComPtr<ID3D12Resource> asked;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&asked));
        mv::vram_test(1000 * kMB, 10000 * kMB);  // the control: plenty of room
        ComPtr<ID3D12Resource> roomed;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&roomed));
        mv::vram_test(0, 0);
        mv::set_vram_guard_rooms(false);
        const bool asMade = asked && mv::vram_refused() == refused0 + 1 && mv::count(mv::kRoomTextures) == rooms0 + 1;
        check(asMade && roomed && errors("vram guard") == 0,
              "vram gate room: usage=8500MB-1 budget=10000MB guard=85% -> the atlas texture made as asked (no room); "
              "usage=1000MB (control) -> its room made");
    }
    // The f1d30 run's MSAA x4, made live (07:57:24): ACE makes its scene targets again at 4 samples while the process
    // uses 12207 of a 12686 MB budget (98%), past the kit's 95% guard (12052 MB). Each must get its room (the guard
    // rooms setting 0, the default): a room left out keeps its passes off the focus views for that texture's life (no
    // post: msaa line, no focus area). Its optional buffers stay the guard's (the focus image is not one: below).
    // Control: the guard as before (ace_multiview_vram_guard_rooms=1) leaves every one out, as the run did.
    {
        constexpr uint64_t kMB = 1ull << 20;
        D3D12_RESOURCE_DESC ms = td;
        ms.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ms.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{ms.Format, 4};
        ms.SampleDesc.Count =
            SUCCEEDED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) &&
                    q.NumQualityLevels
                ? 4
                : 1;
        D3D12_RESOURCE_DESC msDepth = ms;
        msDepth.Format = DXGI_FORMAT_R32_TYPELESS;
        msDepth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        auto makeSet = [&](std::vector<ComPtr<ID3D12Resource>>& out) {
            for (const D3D12_RESOURCE_DESC* d : {&ms, &msDepth, &ms}) {
                ComPtr<ID3D12Resource> t;
                r.device->CreateCommittedResource(
                    &def, D3D12_HEAP_FLAG_NONE, d,
                    d == &msDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                    IID_PPV_ARGS(&t));
                out.push_back(t);
            }
        };
        mv::set_vram_guard(95);
        mv::vram_test(12207 * kMB, 12686 * kMB);
        const uint64_t rooms0 = mv::count(mv::kRoomTextures), refused0 = mv::vram_refused(), past0 = mv::vram_past();
        std::vector<ComPtr<ID3D12Resource>> set;
        makeSet(set);
        const uint64_t rooms1 = mv::count(mv::kRoomTextures), refused1 = mv::vram_refused(), past1 = mv::vram_past();
        const bool layers = std::all_of(set.begin(), set.end(),
                                        [&](const ComPtr<ID3D12Resource>& t) { return t && mv::is_room(t.Get()); });
        mv::set_vram_guard_rooms(true);  // the control: the guard as before
        std::vector<ComPtr<ID3D12Resource>> before;
        makeSet(before);
        const uint64_t rooms2 = mv::count(mv::kRoomTextures), refused2 = mv::vram_refused();
        mv::set_vram_guard_rooms(false);
        mv::vram_test(0, 0);
        mv::set_vram_guard(85);
        const bool ok = rooms1 - rooms0 == 3 && refused1 == refused0 && past1 - past0 == 3 && layers &&
                        errors("vram guard msaa set") == 0;
        const bool ctlOut = rooms2 == rooms1 && refused2 - refused1 == 3;
        std::printf(
            "d3d12 multiview gate vram rooms: usage=12207MB budget=12686MB guard=95%% samples=%u rooms=%llu of 3 "
            "past=%llu refused=%llu all_rooms=%d -> %s\n",
            ms.SampleDesc.Count, static_cast<unsigned long long>(rooms1 - rooms0),
            static_cast<unsigned long long>(past1 - past0), static_cast<unsigned long long>(refused1 - refused0),
            layers ? 1 : 0, ok ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf(
            "d3d12 multiview gate vram rooms control: the guard as before (ace_multiview_vram_guard_rooms=1), "
            "rooms=%llu "
            "left out=%llu -> %s\n",
            static_cast<unsigned long long>(rooms2 - rooms1), static_cast<unsigned long long>(refused2 - refused1),
            ctlOut ? "FAIL as it must" : "CHECK (made)");
        check(ok && ctlOut,
              "vram guard: a game's MSAA targets made live past the guard get their rooms (the focus views' own); "
              "the guard as before leaves them out");
        // The same set made with the process past its OS budget (f1d30: the old targets released only at 07:57:27, the
        // new ones made at :24): our optional buffers are shed at once, before the first room is made (focus
        // culling's let go, the guard shedding); a second set while shedding still gets its rooms, no second shed.
        // Control: past the guard but under the budget (12207 of 12686 MB): no shed.
        mv::vram_guard_reset();
        mv::set_vram_guard(95);
        mv::vram_test(12207 * kMB, 12686 * kMB);
        std::vector<ComPtr<ID3D12Resource>> under;
        makeSet(under);
        const bool ctlNoShed = !mv::vram_shedding();
        const int shedLines0 = log_count("SHEDDING now, before it is made");
        mv::vram_test(12700 * kMB, 12686 * kMB);  // (f1d30 07:57:06: 12184 of a 12166 MB budget: past it already)
        const uint64_t rooms3 = mv::count(mv::kRoomTextures);
        std::vector<ComPtr<ID3D12Resource>> atBudget, whileShedding;
        makeSet(atBudget);
        const bool shedNow = mv::vram_shedding();
        const int shedLines1 = log_count("SHEDDING now, before it is made");
        makeSet(whileShedding);
        const uint64_t rooms4 = mv::count(mv::kRoomTextures);
        const int shedLines2 = log_count("SHEDDING now, before it is made");
        mv::vram_test(0, 0);
        mv::vram_guard_reset();
        mv::set_vram_guard(85);
        // (released here, as ACE releases its MSAA set live: the gates after run on the addresses they free)
        const uint64_t dropped0 = mv::count(mv::kRoomsDropped);
        for (auto* v : {&under, &atBudget, &whileShedding}) v->clear();
        const uint64_t roomsDropped = mv::count(mv::kRoomsDropped) - dropped0;
        const bool shedOk = shedNow && shedLines1 == shedLines0 + 1 && shedLines2 == shedLines1 &&
                            rooms4 - rooms3 == 6 && roomsDropped == 9 && errors("vram guard shed for rooms") == 0;
        std::printf(
            "d3d12 multiview gate vram rooms shed: usage=12700MB budget=12686MB: shed before the first room=%d "
            "(lines %d), rooms while shedding=%llu of 6, a second shed line=%d, released=%llu of 9 -> %s\n",
            shedNow ? 1 : 0, shedLines1 - shedLines0, static_cast<unsigned long long>(rooms4 - rooms3),
            shedLines2 - shedLines1, static_cast<unsigned long long>(roomsDropped), shedOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate vram rooms shed control: past the guard, under the budget (12207 of 12686 MB), "
            "shedding=%d -> %s\n",
            ctlNoShed ? 0 : 1, ctlNoShed ? "FAIL as it must (nothing shed)" : "CHECK (shed)");
        check(shedOk && ctlNoShed,
              "vram guard: a room past the OS's budget sheds our optional buffers at once, before it is made; rooms "
              "still made while shedding; under the budget nothing shed");
        // Records naming a texture by address (a screen mask's read values): a room texture named, then released, is
        // dropped at once; a plain texture named, released, and another made at its address (ACE making its targets
        // again on an MSAA or rain change) is never taken for it. Control: the records kept (as before), the new
        // texture at the old address is taken for the named one (the decoy gate's refusals, f0 runs).
        bool wasRoom = false;
        auto addressRun = [&](bool forget, bool& reused, bool& roomNamed, bool& newNamed) {
            mv::set_records_forget(forget);
            ComPtr<ID3D12Resource> room;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ms, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&room));
            ID3D12Resource* const roomAt = room.Get();
            wasRoom = room && mv::is_room(roomAt);
            mv::mask_test_name(roomAt);
            room.Reset();
            roomNamed = mv::mask_test_named(roomAt);
            D3D12_RESOURCE_DESC plainDesc = td;
            plainDesc.Width = 64;
            plainDesc.Height = 32;
            plainDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            auto makePlain = [&]() {
                ComPtr<ID3D12Resource> t;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plainDesc,
                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&t));
                return t;
            };
            ComPtr<ID3D12Resource> old = makePlain();
            ID3D12Resource* const oldAt = old.Get();
            mv::mask_test_name(oldAt);
            old.Reset();
            std::vector<ComPtr<ID3D12Resource>> tries;  // (held until one lands at the old address)
            ComPtr<ID3D12Resource> again;
            for (int i = 0; i < 64 && !again; ++i) {
                ComPtr<ID3D12Resource> t = makePlain();
                if (t.Get() == oldAt)
                    again = t;
                else
                    tries.push_back(t);
            }
            reused = again != nullptr;
            newNamed = reused && mv::mask_test_named(again.Get());
            mv::set_records_forget(true);
        };
        const uint64_t forgotten0 = mv::mask_records_forgotten();
        bool reused = false, roomNamed = true, newNamed = true;
        addressRun(true, reused, roomNamed, newNamed);
        const uint64_t forgotten = mv::mask_records_forgotten() - forgotten0;
        bool ctlReused = false, ctlRoomNamed = false, ctlNewNamed = false;
        addressRun(false, ctlReused, ctlRoomNamed, ctlNewNamed);
        const bool addrOk =
            wasRoom && reused && !roomNamed && !newNamed && forgotten >= 2 && errors("records by address") == 0;
        std::printf(
            "d3d12 multiview gate records by address: a named room (a room=%d) released: still named=%d; a named "
            "texture released and another made at its address (reused=%d): taken for it=%d; dropped=%llu -> %s\n",
            wasRoom ? 1 : 0, roomNamed ? 1 : 0, reused ? 1 : 0, newNamed ? 1 : 0,
            static_cast<unsigned long long>(forgotten),
            addrOk   ? "PASS"
            : reused ? "CHECK (a record kept past its texture)"
                     : "CHECK (no address reused)");
        std::printf(
            "d3d12 multiview gate records by address control: kept as before, the released room still named=%d, the "
            "new texture at the old address (reused=%d) taken for it=%d -> %s\n",
            ctlRoomNamed ? 1 : 0, ctlReused ? 1 : 0, ctlNewNamed ? 1 : 0,
            ctlRoomNamed && ctlNewNamed ? "FAIL as it must" : "CHECK (the control didn't keep them)");
        check(addrOk,
              "records by address: a texture released, or another made at its address, is dropped from the mask "
              "read values");
        check(ctlRoomNamed && ctlNewNamed, "records by address control: kept, the new texture is taken for the old");
    }

    // The control: one viewport (no stereo pass): nothing doubled, slice 1 only cleared, the check fails as it must.
    // With the census on, that draw into the room targets is in the room census (F1b's list of passes to cover).
    mv::set_switches(true, true, true);
    mv::census_sample_now(0.5, true);
    const uint64_t perEye0 = mv::count(mv::kPerEyeDraws);
    record(false);
    mv::RoomCensusRow row;
    const bool listed = mv::room_census_first(row) && row.draws >= 1 && row.viewports == 1 && row.colourTargets == 1;
    check(listed && mv::count(mv::kPerEyeDraws) > perEye0,
          "room census: a one-viewport draw into the room targets listed by pipeline (1 viewport, 1 colour target)");
    // The table census: a compute pass reading the room colour through a descriptor table and writing a texture of
    // its own (a non-room output: never doubled), and a region copy out of the room colour (ACE's per-view DLSS inputs).
    {
        constexpr char kCs[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { dst[p] = src[p]; })";
        mv::set_switches(true, true,
                         true);  // (on from the game's start in a census run: roots, heaps and views recorded)
        const auto cs = dxil::compile_hlsl(kCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER tp{};
        tp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        tp.DescriptorTable = {2, ranges};
        const std::vector<uint8_t> csRootBlob = serialize({1, &tp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> csRoot;
        r.device->CreateRootSignature(0, csRootBlob.data(), csRootBlob.size(), IID_PPV_ARGS(&csRoot));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = csRoot.Get();
        cd.CS = {cs.data(), cs.size()};
        ComPtr<ID3D12PipelineState> csPso;
        r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&csPso));
        D3D12_RESOURCE_DESC ud = colour->GetDesc();
        ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ud.Width = kEye;  // (not the atlas's size: no room)
        ComPtr<ID3D12Resource> out;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&out));
        // As a game does: views made in a CPU heap, copied into its shader-visible heap.
        ComPtr<ID3D12DescriptorHeap> staging, visible;
        D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
        r.device->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&staging));
        sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        r.device->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&visible));
        const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE c = staging->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        r.device->CreateShaderResourceView(colour.Get(), &sv, c);
        c.ptr += step;
        r.device->CreateUnorderedAccessView(out.Get(), nullptr, nullptr, c);
        r.device->CopyDescriptorsSimple(2, visible->GetCPUDescriptorHandleForHeapStart(),
                                        staging->GetCPUDescriptorHandleForHeapStart(),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ComPtr<ID3D12Resource> perView;
        D3D12_RESOURCE_DESC pv = colour->GetDesc();
        pv.Width = kEye;
        pv.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pv, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&perView));
        mv::census_sample_now(0.5, true);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &b);
        ID3D12DescriptorHeap* heaps[] = {visible.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(csRoot.Get());
        r.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(kEye / 8, kEye / 8, 1);
        D3D12_TEXTURE_COPY_LOCATION to{perView.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX half{kEye, 0, 0, 2 * kEye, kEye, 1};  // the right eye's half, as ACE's per-view DLSS copies
        r.list->CopyTextureRegion(&to, 0, 0, 0, &from, &half);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* run[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, run);
        r.wait();
        mv::PassCensusRow pass;
        const bool passListed = mv::pass_census_of(csPso.Get(), pass) && pass.dispatches == 1 && pass.roomSrv == 1 &&
                                pass.otherUav == 1 && pass.roomUav == 0;
        const size_t copies = mv::copy_census_rows();
        mv::set_switches(true, true, false);
        check(csPso && passListed && copies == 1 && errors("table census") == 0,
              "table census: a dispatch reading the room through its table, writing its own texture, and a region "
              "copy out of the room, listed");
        std::printf("d3d12 multiview gate F1b census: dispatch room_srv=%u room_uav=%u other_uav=%u copies=%zu -> %s\n",
                    pass.roomSrv, pass.roomUav, pass.otherUav, copies,
                    passListed && copies == 1 ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: the same dispatch with the census off is not counted (the census costs nothing outside a census run).
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(csRoot.Get());
        r.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        r.list->Dispatch(kEye / 8, kEye / 8, 1);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        r.queue->ExecuteCommandLists(1, run);
        r.wait();
        mv::PassCensusRow after;
        mv::pass_census_of(csPso.Get(), after);
        std::printf("d3d12 multiview gate F1b census control: a dispatch with the census off, counted %llu -> %s\n",
                    static_cast<unsigned long long>(after.dispatches - pass.dispatches),
                    after.dispatches == pass.dispatches ? "FAIL as it must" : "CHECK (the control was counted)");
        check(after.dispatches == pass.dispatches && errors("table census control") == 0,
              "table census: off, a dispatch isn't counted");

        // The census's cost in a race (ACE: ~17k draws a second outside stereo passes): one sample frame of 17,000
        // draws, against the same frame with the census off. Only the first sight of a pair is scanned.
        constexpr int kDraws = 17000;
        auto timed = [&](bool census) {
            mv::set_switches(true, true, census);
            if (census) mv::census_sample_now(0.5, true);
            LARGE_INTEGER a, z, f;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&a);
            record(false, false, kDraws);
            QueryPerformanceCounter(&z);
            return 1000.0 * static_cast<double>(z.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
        };
        const double off = timed(false), withCensus = timed(true);
        const mv::CensusCost cost = mv::census_cost();
        mv::set_switches(true, true, false);
        const double perDrawUs = (withCensus - off) * 1000.0 / kDraws;
        // (The debug layer's list wraps the runtime's: each draw reaches our hooks on both, as two pairs.)
        const bool cheap =
            cost.ms < 0.5 && cost.scanned >= 1 && cost.scanned <= 2 && cost.repeats >= kDraws - 1 && !cost.spent;
        check(cheap, "census cost: a 17,000-draw sample frame scans its one pair once, under 0.5 ms of its own");
        std::printf(
            "d3d12 multiview gate F1b census cost: draws=%d scanned=%u repeats=%u census_ms=%.3f frame_ms on=%.1f "
            "off=%.1f (%.2f us a draw incl. WARP's noise) -> %s\n",
            kDraws, cost.scanned, cost.repeats, cost.ms, withCensus, off, perDrawUs,
            cheap ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: a budget of nothing: the sample frame's first scan spends it, the next pass is skipped.
        mv::set_switches(true, true, true);
        mv::census_sample_now(1e-9, true);
        record(false);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(csRoot.Get());
        r.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        r.list->Dispatch(kEye / 8, kEye / 8, 1);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        r.queue->ExecuteCommandLists(1, run);
        r.wait();
        const mv::CensusCost over = mv::census_cost();
        mv::set_switches(true, true, false);
        std::printf("d3d12 multiview gate F1b census control: no budget, scanned=%u skipped=%u -> %s\n", over.scanned,
                    over.skipped,
                    over.spent && over.skipped >= 1 ? "FAIL as it must" : "CHECK (the control wasn't cut)");
        check(over.spent && over.skipped >= 1 && errors("census budget") == 0,
              "census budget: spent, the passes after it skipped until the next sample frame");
    }
    const int wrongCtrl = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
    std::printf("d3d12 multiview gate F1a control: one-viewport pass, focus pixels wrong=%d doubled=%llu -> %s\n",
                wrongCtrl, static_cast<unsigned long long>(mv::count(mv::kDoubledDraws)),
                wrongCtrl > 0 ? "FAIL as it must" : "CHECK (the control passed)");
    check(wrongCtrl > 0 && mv::count(mv::kDoubledDraws) == 1 + ftDoubled,
          "service: control, a one-viewport pass draws no focus views");
    {
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        focus_textures_gates();
        live_eyes_gate(r, colour.Get(), g, [&]() { record(true); }, errors);
        live_dlaa_gate(r, colour.Get(), g, [&]() { record(true); }, errors);
        live_quality_gate(r, colour.Get(), g, [&]() { record(true); }, errors);
        {  // (its pipeline's twin and queue counts, as the focus group gates' twins: the absolute checks later are without)
            const uint64_t made0 = mv::count(mv::kTwinsMade);
            uint64_t h0 = 0, m0 = 0, h1 = 0, m1 = 0;
            mv::twin_queue(h0, m0);
            live_consts_gate(r, colour.Get(), rtv, dsv, vb.Get(), g, errors);
            live_dispatch_gate(r, g, errors);
            live_ahead_gate(r, g, errors);
            focus_hold_gate(r, g);
            focus_corners_gate(r, g, errors);
            live_whole_gate(r, g, errors);
            live_copy_gate(r, g, errors);
            live_mirror_gate(r, g, errors);
            live_rowadd_gate(r, g, errors);
            live_divisor_gate(r, g, errors);
            live_exposure_gate(r, g, errors);
            live_resolve_clear_gate(r, g, errors);
            live_queue_gate(r, g, errors);
            msaa_census_gate(r, g, errors);
            pipeline_entry_gate(r);
            library_compute_gate(r);
            mv::twin_queue(h1, m1);
            grpTwins += mv::count(mv::kTwinsMade) - made0;
            grpHits += h1 - h0;
            grpMisses += m1 - m0;
        }
        ftDoubled += mv::count(mv::kDoubledDraws) - d0;
    }
