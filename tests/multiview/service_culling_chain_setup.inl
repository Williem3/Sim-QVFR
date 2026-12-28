// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus culling in ACE's order and startup, and the setup of ACE's whole culling chain (root signatures,
// bindless passes, Hi-Z, buffers).
            // ACE's order: a frame's draw list recorded before its culling list (another thread), both submitted in
            // one call, the culling's first. At the draws' recording our last finalize is the last frame's; on the GPU
            // the culling runs first, ours right after the game's: the focus draws read this frame's culling from ours,
            // as the game's draws read the game's. Every focus ExecuteIndirect of the culling's commands from ours, no
            // violation, both slices as the doubled route. Control: the culling not made again in that frame (our
            // finalize not whole): the submission finds the draws' read a violation, the setup not culled from there.
            {
                ComPtr<ID3D12CommandAllocator> alloc2;
                ComPtr<ID3D12GraphicsCommandList> list2;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr,
                                            IID_PPV_ARGS(&list2));
                list2->Close();
                auto ace_frame = [&]() {
                    drawsInto(alloc2.Get(), list2.Get(), false);  // (recorded first)
                    visibility(false, false);
                    ID3D12CommandList* both[] = {r.list.Get(), list2.Get()};  // (the culling's list first)
                    r.queue->ExecuteCommandLists(2, both);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                };
                mv::set_focus_cull(1, 2, plain);
                visibility(false);  // (a whole finalize of ours to start from, as the frame before)
                draws();
                mv::frame_from(g, 1.0, 0);
                const mv::FocusCullCounts o0 = mv::focus_cull_counts(true);
                for (int i = 0; i < 3; ++i) ace_frame();
                const mv::FocusCullCounts o1 = mv::focus_cull_counts(true);
                const std::vector<float> a0 = read_slice(r, colour.Get(), 0), a1 = read_slice(r, colour.Get(), 1);
                const int orderErrors = errors("focus cull: ACE's recording order");
                const uint64_t fromOurs = o1.splitCulled - o0.splitCulled;
                uint64_t leftN = 0;
                for (int i = 0; i < mv::kLefts; ++i) leftN += o1.left[i] - o0.left[i];
                const bool orderOk = fromOurs == 12 && leftN == 0 && o1.orderViolations == o0.orderViolations &&
                                     differ(doubledRoute.s0, a0) == 0 && differ(doubledRoute.s1, a1) == 0 &&
                                     orderErrors == 0 && !o1.off;
                std::printf(
                    "d3d12 multiview gate FC6 ACE order: draws recorded before the culling, submitted after it in one "
                    "call: focus ExecuteIndirects from ours=%llu, from the game's=%llu, violations=%llu, slices differ "
                    "%d/%d, errors=%d -> %s\n",
                    static_cast<unsigned long long>(fromOurs), static_cast<unsigned long long>(leftN),
                    static_cast<unsigned long long>(o1.orderViolations - o0.orderViolations),
                    differ(doubledRoute.s0, a0), differ(doubledRoute.s1, a1), orderErrors,
                    orderOk ? "PASS" : "CHECK (draws recorded before their culling not fed from ours, or wrong)");
                check(orderOk,
                      "focus cull: draws recorded before their frame's culling (submitted after it) read our culled "
                      "commands, exactly as the game's read its own");
                mv::FocusCullTest noCull = plain;
                noCull.skipCulling = true;
                mv::set_focus_cull(1, 2, noCull);
                ace_frame();
                const mv::FocusCullCounts o2 = mv::focus_cull_counts(true);
                const bool caught = o2.orderViolations > o1.orderViolations && o2.suspendedNow > o1.suspendedNow;
                std::printf(
                    "d3d12 multiview gate FC6 ACE order control: the culling not made again that frame, "
                    "violations=%llu "
                    "suspended=%llu -> %s\n",
                    static_cast<unsigned long long>(o2.orderViolations - o1.orderViolations),
                    static_cast<unsigned long long>(o2.suspendedNow - o1.suspendedNow),
                    caught ? "FAIL as it must" : "CHECK (a draw read an unwhole culling unseen)");
                check(caught, "focus cull control: draws submitted after an unwhole culling are caught at submission");
                errors("focus cull: ACE order control");
            }
            // A setup's startup in ACE's order: new culling buffers (a new setup: its first culling before ours exist,
            // its finalize not whole), then pipelined frames (the culling's list recorded, the draws recorded and
            // submitted before it in frame 2, then in order). The draws never read ours before a whole finalize of
            // ours was submitted: the setup ends culled, no violation, both slices as the doubled route. Control: ours
            // read once a whole finalize is recorded (the rule before): frame 2's draws are a violation.
            {
                auto fresh_buffers = [&]() {
                    instances = buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
                    countsBuf = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                    commands = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.NumElements = 1024 / 4;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    r.device->CreateUnorderedAccessView(instances.Get(), nullptr, &uv, cpuAt(1));
                    uv.Format = DXGI_FORMAT_UNKNOWN;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(countsBuf.Get(), nullptr, &uv, cpuAt(2));
                    uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(commands.Get(), nullptr, &uv, cpuAt(6));
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(countsBuf.Get(), &sv, cpuAt(4));
                };
                ComPtr<ID3D12CommandAllocator> alloc3;
                ComPtr<ID3D12GraphicsCommandList> list3;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc3));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc3.Get(), nullptr,
                                            IID_PPV_ARGS(&list3));
                list3->Close();
                auto submit = [&](bool drawsFirst) {
                    ID3D12CommandList* order[] = {
                        drawsFirst ? static_cast<ID3D12CommandList*>(list3.Get()) : r.list.Get(),
                        drawsFirst ? static_cast<ID3D12CommandList*>(r.list.Get()) : list3.Get()};
                    r.queue->ExecuteCommandLists(2, order);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                };
                auto startup = [&](const mv::FocusCullTest& t) {
                    mv::set_focus_cull(1, 2, t);
                    fresh_buffers();
                    visibility(true);          // frame 1: the new setup's first culling, before ours exist
                    visibility(false, false);  // frame 2: the culling recorded, the draws recorded and submitted first
                    drawsInto(alloc3.Get(), list3.Get(), false);
                    submit(true);
                    for (int i = 0; i < 4; ++i) {  // frames 3-6: the culling's list recorded and submitted first
                        visibility(false, false);
                        drawsInto(alloc3.Get(), list3.Get(), false);
                        submit(false);
                    }
                    return mv::focus_cull_counts(true);
                };
                const mv::FocusCullCounts b0 = mv::focus_cull_counts(true);
                const mv::FocusCullCounts b1 = startup(plain);
                const std::vector<float> u0 = read_slice(r, colour.Get(), 0), u1 = read_slice(r, colour.Get(), 1);
                const int startErrors = errors("focus cull: a setup's startup in ACE's order");
                const uint64_t fromOursNow = b1.splitCulled - b0.splitCulled;
                const bool startOk = b1.orderViolations == b0.orderViolations && b1.suspendedNow == b0.suspendedNow &&
                                     fromOursNow >= 12 && differ(doubledRoute.s0, u0) == 0 &&
                                     differ(doubledRoute.s1, u1) == 0 && startErrors == 0 && !b1.off;
                std::printf(
                    "d3d12 multiview gate FC7 startup: violations=%llu suspended=%llu focus ExecuteIndirects from "
                    "ours=%llu (no whole finalize submitted yet: %llu), slices differ %d/%d, errors=%d -> %s\n",
                    static_cast<unsigned long long>(b1.orderViolations - b0.orderViolations),
                    static_cast<unsigned long long>(b1.suspendedNow - b0.suspendedNow),
                    static_cast<unsigned long long>(fromOursNow),
                    static_cast<unsigned long long>(b1.left[mv::kLeftNotSubmitted] - b0.left[mv::kLeftNotSubmitted]),
                    differ(doubledRoute.s0, u0), differ(doubledRoute.s1, u1), startErrors,
                    startOk ? "PASS" : "CHECK (a startup violation, or the setup not culled after it)");
                check(startOk,
                      "focus cull: a setup's startup in ACE's order ends culled with no violation (ours read only "
                      "after a whole finalize of ours was submitted)");
                mv::FocusCullTest old = plain;
                old.recordedOnly = true;
                const mv::FocusCullCounts b2 = startup(old);
                errors("focus cull: startup control");
                const bool oldFails = b2.orderViolations > b1.orderViolations && b2.suspendedNow > b1.suspendedNow;
                std::printf(
                    "d3d12 multiview gate FC7 startup control: ours read once a whole finalize is recorded, "
                    "violations=%llu suspended=%llu -> %s\n",
                    static_cast<unsigned long long>(b2.orderViolations - b1.orderViolations),
                    static_cast<unsigned long long>(b2.suspendedNow - b1.suspendedNow),
                    oldFails ? "FAIL as it must" : "CHECK (the startup didn't violate the old rule)");
                check(oldFails, "focus cull control: the old rule violates in the same startup");
                // The suspension ends: whole finalizes submitted in a row, then that setup is culled again.
                mv::set_focus_cull(1, 2, plain);
                for (int i = 0; i < 10; ++i) {
                    visibility(false, false);
                    drawsInto(alloc3.Get(), list3.Get(), false);
                    submit(false);
                }
                const mv::FocusCullCounts b3 = mv::focus_cull_counts(true);
                const bool resumed = b3.suspendedNow < b2.suspendedNow && b3.splitCulled > b2.splitCulled &&
                                     b3.orderViolations == b2.orderViolations;
                std::printf(
                    "d3d12 multiview gate FC7 resume: suspended %llu -> %llu after 10 whole frames, ExecuteIndirects "
                    "from ours=%llu -> %s\n",
                    static_cast<unsigned long long>(b2.suspendedNow), static_cast<unsigned long long>(b3.suspendedNow),
                    static_cast<unsigned long long>(b3.splitCulled - b2.splitCulled),
                    resumed ? "PASS" : "CHECK (the suspended setup never came back)");
                check(resumed, "focus cull: a suspended setup is culled again after whole finalizes in a row");
                for (const char* needle : {"suspended: list", "culled again ("})
                    std::printf("     log: %s\n", log_last(needle).c_str());
            }
            // ACE's whole culling chain, frame by frame (the order an independent read of ACE's frames mapped): two
            // setups used in turn by frame; each frame an upload template copied into the counts (part of them) and
            // both commands buffers, ten culling dispatches in one list (3 with two frustums, 5 with one, 2 of a second
            // culling pipeline with two more SRVs) into the same counts from different entries, a UAV barrier with no
            // resource, the counts to SRV, a finalize through a non-identity commandRemap (instanceCount x 2) and a
            // 20-byte finalize into a second commands buffer, then the commands to INDIRECT_ARGUMENT. The scene list is
            // recorded first, on another thread (4 ExecuteIndirects of 32-byte commands, 2 of 20-byte ones); a post
            // list dispatches a bindless pass whose unbounded texture UAV table spans the followed buffers' views; all
            // three in one submission, the culling's first. Every focus ExecuteIndirect must come from ours, every one
            // accounted for, no violation, the identity proof whole, our views in fixed slots.
            {
                constexpr char kCull2Cs[] = R"(
cbuffer visibilityGlobals : register(b0) {
    column_major float4x4 viewProjectionTransform;
    float3 cameraPosition; float lodDistanceScale;
    uint2 outputInstancesBufferAddress; uint tupleBase; uint statsSlot;
    uint ignoreNearPlaneCulling; float additionalFrustumExtent; uint2 hiZBufferSize;
    column_major float4x4 mainViewProjectionTransform;
    float3 negatedCameraLocation; uint receiverBoundsEnable;
    float currentTimeSec; uint dualFrustumCull; float receiverBoundsMargin; uint receiverBoundsSlot;
    uint carProximityCount; float hiZScreenMarginPixels;
};
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
StructuredBuffer<uint> receiverA : register(t1);
StructuredBuffer<uint> receiverB : register(t2);
#ifdef HIZ
Texture2D<float> hiZTexture : register(t3);
#endif
RWByteAddressBuffer instanceOutputs : register(u0);
RWStructuredBuffer<uint> perActorLodInstanceCount : register(u1);
RWStructuredBuffer<uint> stats : register(u2);
[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint i = tupleBase + id.x;
    InstanceVisibilityEntry e = visibilityEntries[i];
    bool keep = e.meshBoundsMax.x > -0.5 && receiverA[0] + receiverB[1] < 100;
#ifdef HIZ
    keep = keep && hiZTexture.Load(int3(0, 0, 0)) < 2.0;
#endif
    if (dualFrustumCull != 0 && hiZScreenMarginPixels > 1e30) keep = false;
    if (!keep) return;
    uint k;
    InterlockedAdd(perActorLodInstanceCount[i], 1, k);
    instanceOutputs.Store2((i * 4 + (k & 3)) * 8, asuint((e.meshBoundsMin.xy + e.meshBoundsMax.xy) * 0.5));
    InterlockedAdd(stats[statsSlot], 1);
})";
                constexpr char kFin20Cs[] = R"(
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
StructuredBuffer<uint> perActorLodInstanceCount : register(t1);
StructuredBuffer<uint> commandRemap : register(t2);
struct IndirectDrawIndexed { uint indexCountPerInstance; uint instanceCount; uint startIndexLocation;
                             int baseVertexLocation; uint startInstanceLocation; };
RWStructuredBuffer<IndirectDrawIndexed> outputCommands : register(u0);
[numthreads(8, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint c = id.x;
    outputCommands[c].instanceCount = perActorLodInstanceCount[commandRemap[c]] * 2 +
                                      (visibilityEntries[0].lodOut > 1e30 ? 1 : 0);
})";
                // (a bindless post pass: an unbounded array of texture UAVs; `variant` only changes its bytes)
                auto bindless_cs = [&](int variant) {
                    std::string src = R"(
RWTexture2D<float4> images[] : register(u0, space1);
cbuffer post : register(b0) { uint image; };
[numthreads(1, 1, 1)] void main() { images[NonUniformResourceIndex(image)][uint2(0, 0)] = float4(1, 0, 0, VARIANT); })";
                    src.replace(src.find("VARIANT"), 7, std::to_string(variant));
                    return dxil::compile_hlsl(src, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                };
                constexpr char kActorCs[] = R"(
RWStructuredBuffer<uint> perActorLodInstanceCount : register(u0);
RWStructuredBuffer<uint> dispatchArgs : register(u1);
[numthreads(1, 1, 1)] void main() { InterlockedAdd(perActorLodInstanceCount[0], 0); dispatchArgs[0] = 1; })";
                const auto cull2Cs = dxil::compile_hlsl(kCull2Cs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const auto hizCs =
                    dxil::compile_hlsl(kCull2Cs, {L"-T", L"cs_6_0", L"-E", L"main", L"-D", L"HIZ"}, &err);
                const auto fin20Cs = dxil::compile_hlsl(kFin20Cs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const auto actorCs = dxil::compile_hlsl(kActorCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const auto bindCs = bindless_cs(1);
                // The reflection rule's parse, offline: the bindless pass's UAVs are textures (unbounded), the
                // culling's buffers; the actor culling is named as the chain's.
                const std::vector<mv::cull::UavBinding> bu =
                    mv::cull::uav_bindings(dxil::disassemble(bindCs.data(), bindCs.size()));
                const std::vector<mv::cull::UavBinding> cu =
                    mv::cull::uav_bindings(dxil::disassemble(cullCs.data(), cullCs.size()));
                const std::string chain = mv::cull::chain_uavs(dxil::disassemble(actorCs.data(), actorCs.size()));
                const bool parsed = bu.size() == 1 && !bu[0].buffer && bu[0].count == UINT32_MAX && bu[0].space == 1 &&
                                    !mv::cull::buffer_uav_at(bu, 1, 5) && cu.size() == 3 &&
                                    mv::cull::buffer_uav_at(cu, 0, 0) && mv::cull::buffer_uav_at(cu, 0, 2) &&
                                    !mv::cull::buffer_uav_at(cu, 0, 3) &&
                                    chain == "perActorLodInstanceCount dispatchArgs";
                std::printf(
                    "d3d12 multiview gate FC8 reflection: bindless uavs=%zu buffer=%d unbounded=%d space=%u; culling "
                    "uavs=%zu u0..u2 buffers=%d; actor chain=\"%s\" -> %s\n",
                    bu.size(), bu.empty() ? -1 : int(bu[0].buffer), bu.empty() ? -1 : int(bu[0].count == UINT32_MAX),
                    bu.empty() ? 0u : bu[0].space, cu.size(),
                    int(mv::cull::buffer_uav_at(cu, 0, 0) && mv::cull::buffer_uav_at(cu, 0, 2)), chain.c_str(),
                    parsed ? "PASS" : "CHECK (the Resource Bindings rows read wrong)");
                check(parsed,
                      "focus cull: a shader's UAV bindings read from its reflection (buffers, textures, bindless)");

                // Root signatures: the second culling's (two more SRV tables, t1 t2; the Hi-Z one a third, t3), the
                // bindless pass's (an unbounded texture UAV table in space 1, a constant), the actor culling's.
                D3D12_DESCRIPTOR_RANGE c2r[7];
                D3D12_ROOT_PARAMETER c2p[8] = {};
                c2p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                c2p[0].Constants = {0, 0, 54};
                c2p[1] = table(c2r[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0);
                c2p[2] = table(c2r[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0);
                c2p[3] = table(c2r[2], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1);
                c2p[4] = table(c2r[3], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2);
                c2p[5] = table(c2r[4], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1);
                c2p[6] = table(c2r[5], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2);
                c2p[7] = table(c2r[6], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3);
                const std::vector<uint8_t> c2Blob = serialize({7, c2p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE}),
                                           hzBlob = serialize({8, c2p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                D3D12_DESCRIPTOR_RANGE br{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT_MAX, 0, 1, 0};
                D3D12_ROOT_PARAMETER bp[2] = {};
                bp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                bp[0].DescriptorTable = {1, &br};
                bp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                bp[1].Constants = {0, 0, 1};
                const std::vector<uint8_t> bBlob = serialize({2, bp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                D3D12_DESCRIPTOR_RANGE ar[2];
                D3D12_ROOT_PARAMETER ap[2] = {table(ar[0], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0),
                                              table(ar[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1)};
                const std::vector<uint8_t> aBlob = serialize({2, ap, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                ComPtr<ID3D12RootSignature> cull2Root, hizRoot, bindRoot, actorRoot;
                r.device->CreateRootSignature(0, c2Blob.data(), c2Blob.size(), IID_PPV_ARGS(&cull2Root));
                r.device->CreateRootSignature(0, hzBlob.data(), hzBlob.size(), IID_PPV_ARGS(&hizRoot));
                r.device->CreateRootSignature(0, bBlob.data(), bBlob.size(), IID_PPV_ARGS(&bindRoot));
                r.device->CreateRootSignature(0, aBlob.data(), aBlob.size(), IID_PPV_ARGS(&actorRoot));
                mv::FocusCullTest chainTest = plain;
                chainTest.idleFrames = 8;  // (the earlier gates' setups let go: under the count cap)
                mv::set_focus_cull(1, 1, chainTest);
                const mv::FocusCullCounts p0 = mv::focus_cull_counts();
                auto pipe = [&](ID3D12RootSignature* root, const std::vector<uint8_t>& bytes) {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                    d.pRootSignature = root;
                    d.CS = {bytes.data(), bytes.size()};
                    ComPtr<ID3D12PipelineState> out;
                    r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&out));
                    return out;
                };
                ComPtr<ID3D12PipelineState> cull2Pso = pipe(cull2Root.Get(), cull2Cs),
                                            hizPso = pipe(hizRoot.Get(), hizCs),
                                            fin20Pso = pipe(finRoot.Get(), fin20Cs),
                                            bindPso = pipe(bindRoot.Get(), bindCs),
                                            actorPso = pipe(actorRoot.Get(), actorCs);
                const auto reflectBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (mv::focus_cull_counts().uavsKnown < p0.uavsKnown + 5 &&
                       std::chrono::steady_clock::now() < reflectBy)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                // (two bindless passes made with their reflection left pending: read at their first dispatch, or
                // not at all in the control)
                mv::FocusCullTest deferTest = chainTest;
                deferTest.deferReflection = true;
                mv::set_focus_cull(1, 1, deferTest);
                const auto bind2Cs = bindless_cs(2), bind3Cs = bindless_cs(3);
                ComPtr<ID3D12PipelineState> bind2Pso = pipe(bindRoot.Get(), bind2Cs),
                                            bind3Pso = pipe(bindRoot.Get(), bind3Cs);
                mv::set_focus_cull(1, 1, chainTest);

                // The image the bindless pass writes (heap 60), the Hi-Z texture (heap 61).
                D3D12_RESOURCE_DESC texDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                            0,
                                            4,
                                            4,
                                            1,
                                            1,
                                            DXGI_FORMAT_R32G32B32A32_FLOAT,
                                            {1, 0},
                                            D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                ComPtr<ID3D12Resource> postImage, hiZ;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  IID_PPV_ARGS(&postImage));
                texDesc.Format = DXGI_FORMAT_R32_FLOAT;
                texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&hiZ));
                r.device->CreateUnorderedAccessView(postImage.Get(), nullptr, nullptr, cpuAt(60));
                r.device->CreateShaderResourceView(hiZ.Get(), nullptr, cpuAt(61));
                // A non-identity commandRemap (reversed) at heap 19; the frame's upload template; a dispatch's
                // arguments; the actor culling's other buffer (heap 18).
                ComPtr<ID3D12Resource> remap2 = buffer(up, 32, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                       templ2 = buffer(up, 1024, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                       dispatchArgs = buffer(up, 16, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                       scratch = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                {
                    void* q = nullptr;
                    remap2->Map(0, nullptr, &q);
                    for (uint32_t i = 0; i < 8; ++i) static_cast<uint32_t*>(q)[i] = 7 - i;
                    remap2->Unmap(0, nullptr);
                    templ2->Map(0, nullptr, &q);
                    auto* tp = static_cast<uint8_t*>(q);
                    std::memset(tp, 0, 1024);
                    for (uint32_t c = 0; c < 8; ++c) {
                        const uint64_t va = objData->GetGPUVirtualAddress();
                        const uint32_t cmd[5] = {6, 0, 0, 0, c * 4};
                        std::memcpy(tp + 256 + c * 32, &va, 8);
                        std::memcpy(tp + 256 + c * 32 + 8, cmd, 20);
                        std::memcpy(tp + 512 + c * 20, cmd, 20);
                    }
                    templ2->Unmap(0, nullptr);
                    dispatchArgs->Map(0, nullptr, &q);
                    const uint32_t one[4] = {1, 1, 1, 0};
                    std::memcpy(q, one, 16);
                    dispatchArgs->Unmap(0, nullptr);
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(remap2.Get(), &sv, cpuAt(19));
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(scratch.Get(), nullptr, &uv, cpuAt(18));
                }
                // A setup's buffers and their views from heap slot `base` (instances, counts UAV, counts SRV,
                // commands, 20-byte commands); a CPU heap for a clear's view.
                struct ChainSet {
                    ComPtr<ID3D12Resource> instances, counts, commands, commands20;
                    UINT base = 0;
                };
                ComPtr<ID3D12DescriptorHeap> cpuHeap;
                D3D12_DESCRIPTOR_HEAP_DESC chd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
                r.device->CreateDescriptorHeap(&chd, IID_PPV_ARGS(&cpuHeap));
                auto chain_set = [&](UINT base) {
                    ChainSet st;
                    st.base = base;
                    st.instances = buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
                    st.counts = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                    st.commands = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                    st.commands20 = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.NumElements = 1024 / 4;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    r.device->CreateUnorderedAccessView(st.instances.Get(), nullptr, &uv, cpuAt(base));
                    uv.Format = DXGI_FORMAT_UNKNOWN;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(st.counts.Get(), nullptr, &uv, cpuAt(base + 1));
                    uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(st.commands.Get(), nullptr, &uv, cpuAt(base + 3));
                    uv.Buffer = {0, 8, 20, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(st.commands20.Get(), nullptr, &uv, cpuAt(base + 4));
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(st.counts.Get(), &sv, cpuAt(base + 2));
                    return st;
                };
                ChainSet sets2[2] = {chain_set(20), chain_set(26)};
