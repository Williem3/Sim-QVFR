// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Instance doubling through the service, the GPU profile's phases and focus culling stage 1 up to the focus
// boxes.
    // F1 stage 2, instance doubling through the service: a stereo pipeline with a per-instance element (step rate 1)
    // drawn from StartInstanceLocation 1, directly and by an ExecuteIndirect whose signature sets the game's root
    // constants before its draw, its arguments and count written by a compute pass on the GPU (2 commands at most, the
    // count 1: the second, 7 instances, must not draw).
    {
        constexpr char kInstVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, float2 off : OFFSET, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + off + shift.xy, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
        constexpr char kArgsCs[] = R"(
RWByteAddressBuffer args : register(u0);
RWByteAddressBuffer count : register(u1);
[numthreads(1, 1, 1)] void main() {
    args.Store4(0, uint4(0, 0, 0, 0));
    args.Store4(16, uint4(4, 2, 0, 1));
    args.Store4(48, uint4(0, 0, 0, 0));
    args.Store4(64, uint4(4, 7, 0, 0));
    count.Store(0, 1);
})";
        const auto ivs = dxil::compile_hlsl(kInstVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        const auto acs = dxil::compile_hlsl(kArgsCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        const D3D12_INPUT_ELEMENT_DESC il[2] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"OFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC ipd = pd;
        ipd.VS = {ivs.data(), ivs.size()};
        ipd.InputLayout = {il, 2};
        const uint64_t twins0 = mv::count(mv::kTwinsMade);
        ComPtr<ID3D12PipelineState> ipso;
        r.device->CreateGraphicsPipelineState(&ipd, IID_PPV_ARGS(&ipso));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsMade) == twins0 && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // The per-instance data: elements 1 and 2 (the game's two instances from 1) the eyes' offset 0; every other
        // element moves the square (a wrong fetch shows).
        float inst[16];
        for (int i = 0; i < 8; ++i) inst[2 * i] = inst[2 * i + 1] = (i == 1 || i == 2) ? 0.0f : 0.25f;
        ComPtr<ID3D12Resource> ivb, args, cnt;
        D3D12_RESOURCE_DESC ib = bd;
        ib.Width = sizeof(inst);
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ib, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&ivb));
        ivb->Map(0, nullptr, &p);
        std::memcpy(p, inst, sizeof(inst));
        ivb->Unmap(0, nullptr);
        D3D12_RESOURCE_DESC ab = bd;
        ab.Width = 256;
        ab.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&args));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&cnt));
        D3D12_ROOT_PARAMETER up2[2] = {};
        for (UINT i = 0; i < 2; ++i) {
            up2[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            up2[i].Descriptor = {i, 0};
        }
        const std::vector<uint8_t> csBlob = serialize({2, up2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> csRoot;
        r.device->CreateRootSignature(0, csBlob.data(), csBlob.size(), IID_PPV_ARGS(&csRoot));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = csRoot.Get();
        cpd.CS = {acs.data(), acs.size()};
        ComPtr<ID3D12PipelineState> csPso;
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso));
        D3D12_INDIRECT_ARGUMENT_DESC ad[2] = {};
        ad[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        ad[0].Constant = {0, 0, 4};
        ad[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_COMMAND_SIGNATURE_DESC sd{48, 2, ad, 0};
        ComPtr<ID3D12CommandSignature> sig;
        r.device->CreateCommandSignature(&sd, root.Get(), IID_PPV_ARGS(&sig));
        const mv::IndirectLayout lay = mv::indirect_layout(sd);
        auto draw = [&](bool indirect) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), csPso.Get());
            r.list->SetComputeRootSignature(csRoot.Get());
            r.list->SetComputeRootUnorderedAccessView(0, args->GetGPUVirtualAddress());
            r.list->SetComputeRootUnorderedAccessView(1, cnt->GetGPUVirtualAddress());
            r.list->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Transition = {args.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            b[1].Transition = {cnt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            r.list->ResourceBarrier(2, b);
            r.list->SetPipelineState(ipso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            const float shift[4] = {0.5f, 0.5f, 0, 0}, zero[4] = {};  // (the signature's constants set 0 again)
            r.list->SetGraphicsRoot32BitConstants(0, 4, indirect ? shift : zero, 0);
            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            r.list->RSSetScissorRects(2, sc);
            r.list->RSSetViewports(2, v);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{vb->GetGPUVirtualAddress(), sizeof(verts), 8},
                                                      {ivb->GetGPUVirtualAddress(), sizeof(inst), 8}};
            r.list->IASetVertexBuffers(0, 2, vbvs);
            if (indirect)
                r.list->ExecuteIndirect(sig.Get(), 2, args.Get(), 0, cnt.Get(), 0);
            else
                r.list->DrawInstanced(4, 2, 0, 1);
            std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
            std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
            r.list->ResourceBarrier(2, b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        // Depth against colour: 0.5 exactly where a copy of the square was drawn, 1 elsewhere (both slices).
        auto depth_wrong = [&](UINT slice, const std::vector<float>& c) {
            const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
            const UINT pitch = kAtlasW * 4;  // (512: 256-aligned)
            D3D12_RESOURCE_DESC rbd = bd;
            rbd.Width = pitch * kEye;
            ComPtr<ID3D12Resource> back;
            r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&back));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_D32_FLOAT, kAtlasW, kEye, 1, pitch};
            D3D12_TEXTURE_COPY_LOCATION src{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            src.SubresourceIndex = slice;
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
            void* mapped = nullptr;
            back->Map(0, nullptr, &mapped);
            const float* z = static_cast<const float*>(mapped);
            int wrong = 0;
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kAtlasW; ++x) {
                    const float d = z[y * kAtlasW + x];
                    wrong += (c[(y * kAtlasW + x) * 4] != -1.0f ? d == 0.5f : d == 1.0f) ? 0 : 1;
                }
            back->Unmap(0, nullptr);
            return wrong;
        };
        struct Seen {
            int eyes, focus, depth0, depth1;
        };
        auto look = [&]() {
            const std::vector<float> s0 = read_slice(r, colour.Get(), 0), s1 = read_slice(r, colour.Get(), 1);
            return Seen{wrong_eyes(), wrong_focus_pixels(s1, used), depth_wrong(0, s0), depth_wrong(1, s1)};
        };
        errors("before doubling");
        const uint64_t d0 = mv::count(mv::kDoubledDraws), i0 = mv::count(mv::kDoubledIndirect);
        draw(false);
        const Seen direct = look();
        const int directErrors = errors("doubled draw");
        draw(true);
        const Seen indirect = look();
        const int indirectErrors = errors("doubled ExecuteIndirect");
        const bool counted = mv::count(mv::kDoubledDraws) == d0 + 1 && mv::count(mv::kDoubledIndirect) == i0 + 1;
        const bool ok = ipso && sig && mv::count(mv::kTwinsMade) > twins0 && lay.kind == 1 &&
                        lay.instanceOffset == 20 && lay.commandBytes == 32 && direct.eyes == 0 && direct.focus == 0 &&
                        direct.depth0 == 0 && direct.depth1 == 0 && indirect.eyes == 0 && indirect.focus == 0 &&
                        indirect.depth0 == 0 && indirect.depth1 == 0 && directErrors == 0 && indirectErrors == 0 &&
                        counted;
        std::printf(
            "d3d12 multiview gate F1 doubling: direct eyes=%d focus=%d depth=%d/%d errors=%d; indirect eyes=%d "
            "focus=%d "
            "depth=%d/%d errors=%d (signature: constants then DRAW at +%u, stride 48, GPU-written args and count); "
            "doubled draws=%llu indirect=%llu -> %s\n",
            direct.eyes, direct.focus, direct.depth0, direct.depth1, directErrors, indirect.eyes, indirect.focus,
            indirect.depth0, indirect.depth1, indirectErrors, lay.instanceOffset - 4,
            static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - d0),
            static_cast<unsigned long long>(mv::count(mv::kDoubledIndirect) - i0),
            ok ? "PASS" : "CHECK (see the FAIL lines)");
        check(ok,
              "doubling: a direct draw and an ExecuteIndirect (GPU-written arguments and count) each draw the eyes "
              "in slice 0 and both focus views in slice 1, colour and depth, no debug layer error");
        // Control: the second draw off (no doubling): the eyes only, the focus check fails.
        mv::set_switches(false, true, false);
        draw(false);
        const Seen offDirect = look();
        draw(true);
        const Seen offIndirect = look();
        mv::set_switches(true, true, false);
        const bool ctrl = offDirect.eyes == 0 && offDirect.focus > 0 && offIndirect.eyes == 0 &&
                          offIndirect.focus > 0 && errors("doubling control") == 0;
        std::printf(
            "d3d12 multiview gate F1 doubling control: no doubling, direct focus wrong=%d, indirect focus wrong=%d "
            "(eyes "
            "%d/%d) -> %s\n",
            offDirect.focus, offIndirect.focus, offDirect.eyes, offIndirect.eyes,
            ctrl ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
        check(ctrl, "doubling control: without doubling the focus views stay empty, the eyes right");
        // The GPU profile's P4 and P5 (each list latches its phase at reset): P4 draws the stereo ExecuteIndirect for
        // the eyes only and still doubles the direct draw; P5 the other way round. The eyes stay right in both.
        {
            auto phase_run = [&](int phase, bool indirect) {
                prof::test_phase(phase);
                const uint64_t dd = mv::count(mv::kDoubledDraws), di = mv::count(mv::kDoubledIndirect);
                draw(indirect);
                prof::test_phase(-1);
                const bool eyesOk = wrong_eyes() == 0;
                return std::pair<uint64_t, bool>{
                    (mv::count(mv::kDoubledDraws) - dd) + (mv::count(mv::kDoubledIndirect) - di), eyesOk};
            };
            const auto p4Ei = phase_run(prof::kP4, true), p4Draw = phase_run(prof::kP4, false);
            const auto p5Ei = phase_run(prof::kP5, true), p5Draw = phase_run(prof::kP5, false);
            const int phaseErrors = errors("GPU profile phases P4/P5");
            const bool phasesOk = p4Ei.first == 0 && p4Draw.first == 1 && p5Ei.first == 1 && p5Draw.first == 0 &&
                                  p4Ei.second && p4Draw.second && p5Ei.second && p5Draw.second && phaseErrors == 0;
            std::printf(
                "d3d12 multiview gate GP phases: P4 doubled ei=%llu draw=%llu, P5 doubled ei=%llu draw=%llu, eyes "
                "right=%d/%d/%d/%d errors=%d -> %s\n",
                static_cast<unsigned long long>(p4Ei.first), static_cast<unsigned long long>(p4Draw.first),
                static_cast<unsigned long long>(p5Ei.first), static_cast<unsigned long long>(p5Draw.first), p4Ei.second,
                p4Draw.second, p5Ei.second, p5Draw.second, phaseErrors,
                phasesOk ? "PASS" : "CHECK (a phase doubled what it must leave to the eyes, or the reverse)");
            check(phasesOk, "gpu profile P4: stereo ExecuteIndirects eyes only, P5: stereo direct draws eyes only");
            // Control: P3 (no split) must double the ExecuteIndirect: P4's "eyes only" fails there.
            const auto ctrlEi = phase_run(prof::kP3, true);
            std::printf(
                "d3d12 multiview gate GP phases control: P3's ExecuteIndirect doubled=%llu (eyes only: %d) -> %s\n",
                static_cast<unsigned long long>(ctrlEi.first), ctrlEi.first == 0,
                ctrlEi.first == 1 ? "FAIL as it must" : "CHECK (P3 left the ExecuteIndirect alone)");
            check(ctrlEi.first == 1, "gpu profile control: without P4 the ExecuteIndirect is doubled");
        }
        mv::frame_from(g, 1.0, 0);  // (the frame that drew them ends: the next one starts whole)
        // Focus culling, stage 1 (compute only): an ACE-shaped visibility list. Its culling shader (the names ACE's
        // reflection holds: visibilityGlobals at 54 root constants, instanceOutputs, perActorLodInstanceCount, stats)
        // keeps an entry in either frustum (or one of the last carProximityCount); a dual-frustum dispatch for the eyes
        // (entries 0-3: inside both focus boxes, straddling the left one's edge, in the eye outside both boxes, out of
        // the eye but kept by car proximity) and a single one (entries 4-7, a "shadow" view); the finalize writes
        // instanceCount = count x 2 into 32-byte commands copied each frame from an upload template, as ACE's.
        {
            constexpr char kCullCs[] = R"(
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
RWByteAddressBuffer instanceOutputs : register(u0);
RWStructuredBuffer<uint> perActorLodInstanceCount : register(u1);
RWStructuredBuffer<uint> stats : register(u2);
bool inside(float4x4 m, float3 lo, float3 hi) {
    bool l = true, r = true, b = true, t = true, behind = true;
    for (uint c = 0; c < 8; ++c) {
        float3 p = float3((c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z);
        float4 q = mul(m, float4(p, 1));
        l = l && q.x < -q.w; r = r && q.x > q.w; b = b && q.y < -q.w; t = t && q.y > q.w; behind = behind && q.w <= 0;
    }
    return !(l || r || b || t || behind);
}
[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint i = tupleBase + id.x;
    InstanceVisibilityEntry e = visibilityEntries[i];
    bool keep = id.x >= 4 - min(carProximityCount, 4u);
    keep = keep || inside(viewProjectionTransform, e.meshBoundsMin, e.meshBoundsMax);
    keep = keep || (dualFrustumCull != 0 && inside(mainViewProjectionTransform, e.meshBoundsMin, e.meshBoundsMax));
    if (hiZScreenMarginPixels > 1e30 || lodDistanceScale > 1e30) keep = false;
    if (!keep) return;
    uint k;
    InterlockedAdd(perActorLodInstanceCount[i], 1, k);
    instanceOutputs.Store2((i * 4 + k) * 8, asuint((e.meshBoundsMin.xy + e.meshBoundsMax.xy) * 0.5));
    InterlockedAdd(stats[statsSlot], 1);
})";
            constexpr char kFinalizeCs[] = R"(
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
StructuredBuffer<uint> perActorLodInstanceCount : register(t1);
StructuredBuffer<uint> commandRemap : register(t2);
struct IndirectDrawIndexed { uint indexCountPerInstance; uint instanceCount; uint startIndexLocation;
                             int baseVertexLocation; uint startInstanceLocation; };
struct IndirectObjectDrawIndexed { uint2 objectDataAddress; IndirectDrawIndexed args; uint __padCommand; };
RWStructuredBuffer<IndirectObjectDrawIndexed> outputCommands : register(u0);
[numthreads(8, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint c = id.x;
    outputCommands[c].args.instanceCount = perActorLodInstanceCount[commandRemap[c]] * 2 +
                                           (visibilityEntries[0].lodOut > 1e30 ? 1 : 0);
})";
            const auto cullCs = dxil::compile_hlsl(kCullCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
            const auto finCs = dxil::compile_hlsl(kFinalizeCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
            const std::string cullIr = dxil::disassemble(cullCs.data(), cullCs.size());
            const mv::cull::CullShape shape = mv::cull::cull_shape(cullIr);
            const mv::cull::FinalizeShape fshape =
                mv::cull::finalize_shape(dxil::disassemble(finCs.data(), finCs.size()));
            const mv::cull::CullShape noShape = mv::cull::cull_shape(dxil::disassemble(finCs.data(), finCs.size()));
            const bool shapes = shape.found && !shape.hiZ && shape.cbBytes == 216 && shape.viewProj == 0 &&
                                shape.mainViewProj == 112 && shape.dual == 196 && shape.instances.reg == 0 &&
                                shape.counts.reg == 1 && shape.stats.reg == 2 && fshape.found && fshape.stride == 32 &&
                                fshape.instanceCount == 12 && fshape.counts.reg == 1 && !noShape.found;
            std::printf(
                "d3d12 multiview gate FC1 shapes: cull found=%d cb=%u B frustums +%d/+%d dual +%d u%u/u%u/u%u; "
                "finalize "
                "found=%d stride=%u instanceCount +%d; the finalize as a culling found=%d -> %s\n",
                shape.found, shape.cbBytes, shape.viewProj, shape.mainViewProj, shape.dual, shape.instances.reg,
                shape.counts.reg, shape.stats.reg, fshape.found, fshape.stride, fshape.instanceCount, noShape.found,
                shapes ? "PASS" : "CHECK (the reflection's names or offsets)");
            check(shapes, "focus cull: the culling and finalize shaders found by their reflection, offsets from it");
            // The remap's maths: a box at (0.25, -0.25) half 0.5: its corners map to clip -+w (margin 1).
            {
                uint32_t m[16] = {};
                const float one = 1.0f;
                for (int k = 0; k < 4; ++k) std::memcpy(&m[5 * k], &one, 4);  // identity
                const float rmp[4] = {2.0f, 2.0f, -0.5f, 0.5f};
                mv::cull::remap_matrix(m, rmp, 1.0f);
                float v[16];
                std::memcpy(v, m, sizeof(v));
                // clip(x=0.75, y=0.25, w=1) = (2*0.75 - 0.5, 2*0.25 + 0.5) = (1, 1): the box's corner
                const float cx = v[0] * 0.75f + v[4] * 0.25f + v[12], cy = v[1] * 0.75f + v[5] * 0.25f + v[13];
                const bool maths = close_to(cx, 1.0, 1e-6) && close_to(cy, 1.0, 1e-6);
                std::printf("d3d12 multiview gate FC1 remap: corner -> %.3f,%.3f -> %s\n", cx, cy,
                            maths ? "PASS" : "CHECK (the box's corner isn't at the clip edge)");
                check(maths, "focus cull: a frustum remapped to a box puts its corner on the clip edge");
            }
            {  // The guard's reference and the argument fit (pure): 8 commands of 32 B, instanceCount at +4.
                uint8_t cmds[256] = {};
                for (uint32_t c = 0; c < 8; ++c) {
                    const uint32_t n = c + 1;
                    std::memcpy(cmds + c * 32 + 4, &n, 4);
                }
                uint8_t poisoned[256];
                std::memcpy(poisoned, cmds, sizeof(poisoned));
                const uint32_t garbage = 3000000000u;
                std::memcpy(poisoned + 3 * 32 + 4, &garbage, 4);
                const uint64_t bound = mv::cull::instance_bound(1024);
                const uint32_t keptTrips = mv::cull::guard_commands(cmds, sizeof(cmds), 32, 4, bound);
                const uint32_t badTrips = mv::cull::guard_commands(poisoned, sizeof(poisoned), 32, 4, bound);
                bool allZero = true;
                for (uint32_t c = 0; c < 8; ++c) {
                    uint32_t n = 0;
                    std::memcpy(&n, poisoned + c * 32 + 4, 4);
                    allZero = allZero && !n;
                }
                const bool fits = mv::cull::args_fit(0, 8, 32, 20, 256) && mv::cull::args_fit(224, 1, 32, 20, 256) &&
                                  !mv::cull::args_fit(240, 1, 32, 20, 256) && !mv::cull::args_fit(0, 9, 32, 20, 256) &&
                                  !mv::cull::args_fit(0, 2, 16, 20, 4096) && mv::cull::args_fit(4096, 0, 32, 20, 256);
                const bool pure = bound == 256 && keptTrips == 0 && badTrips == 1 && allZero && fits;
                std::printf(
                    "d3d12 multiview gate FC9 guard logic: bound=%llu, counts 1-8 kept=%d, one at %u zeroed all=%d, "
                    "argument fit=%d -> %s\n",
                    static_cast<unsigned long long>(bound), keptTrips == 0 ? 1 : 0, garbage, allZero ? 1 : 0,
                    fits ? 1 : 0, pure ? "PASS" : "CHECK");
                check(pure, "focus cull: the guard's reference zeroes all past the bound, none under; arguments fit");
            }

            // The game's objects: root signatures, pipelines (made with focus culling on: their reflection read),
            // a shader-visible heap big enough for our tail.
            mv::set_focus_cull(1, 1, {-1, false, 0, 0, true});
            auto table = [](D3D12_DESCRIPTOR_RANGE& range, D3D12_DESCRIPTOR_RANGE_TYPE t, UINT reg) {
                range = {t, 1, reg, 0, 0};
                D3D12_ROOT_PARAMETER p{};
                p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                p.DescriptorTable = {1, &range};
                return p;
            };
            D3D12_DESCRIPTOR_RANGE cr[4], fr[4];
            D3D12_ROOT_PARAMETER cp[5] = {};
            cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            cp[0].Constants = {0, 0, 54};
            cp[1] = table(cr[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0);
            cp[2] = table(cr[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0);
            cp[3] = table(cr[2], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1);
            cp[4] = table(cr[3], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2);
            D3D12_ROOT_PARAMETER fp[4] = {
                table(fr[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0), table(fr[1], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1),
                table(fr[2], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2), table(fr[3], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0)};
            const std::vector<uint8_t> cullBlob = serialize({5, cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE}),
                                       finBlob = serialize({4, fp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
            ComPtr<ID3D12RootSignature> cullRoot, finRoot;
            r.device->CreateRootSignature(0, cullBlob.data(), cullBlob.size(), IID_PPV_ARGS(&cullRoot));
            r.device->CreateRootSignature(0, finBlob.data(), finBlob.size(), IID_PPV_ARGS(&finRoot));
            const mv::FocusCullCounts c0 = mv::focus_cull_counts();
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = cullRoot.Get();
            cd.CS = {cullCs.data(), cullCs.size()};
            ComPtr<ID3D12PipelineState> cullPso, finPso;
            r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cullPso));
            cd.pRootSignature = finRoot.Get();
            cd.CS = {finCs.data(), finCs.size()};
            r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&finPso));
            const auto cullBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while ((mv::focus_cull_counts().cullPipes == c0.cullPipes ||
                    mv::focus_cull_counts().finalizePipes == c0.finalizePipes) &&
                   std::chrono::steady_clock::now() < cullBy)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            mv::set_stages(mv::kStagePost, true);  // (the heap's tail of ours: made with the post stage on)
            ComPtr<ID3D12DescriptorHeap> heap;
            D3D12_DESCRIPTOR_HEAP_DESC vhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
            r.device->CreateDescriptorHeap(&vhd, IID_PPV_ARGS(&heap));
            mv::set_stages(0, true);
            const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            auto cpuAt = [&](UINT i) {
                return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * step};
            };
            auto gpuAt = [&](UINT i) {
                return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * step};
            };
            // The game's buffers: entries and the templates (upload), instances, counts, commands, stats (default).
            struct Entry {
                float lo[3], lod0, hi[3], lod1;
            };
            const Entry entries[8] = {
                {{-0.1f, -0.1f, 0.4f}, 0, {0.1f, 0.1f, 0.6f}, 0},    // A: inside both focus boxes
                {{-0.7f, -0.1f, 0.4f}, 0, {-0.4f, 0.1f, 0.6f}, 0},   // B: across the left box's edge
                {{-0.95f, 0.8f, 0.4f}, 0, {-0.85f, 0.9f, 0.6f}, 0},  // C: in the eye, outside both boxes
                {{1.5f, 1.5f, 0.4f}, 0, {1.6f, 1.6f, 0.6f}, 0},      // D: out of the eye (car proximity keeps it)
                {{-0.9f, -0.9f, 0.4f}, 0, {0.9f, 0.9f, 0.6f}, 0},    // 4-7: the single-frustum dispatch's
                {{0.2f, 0.2f, 0.4f}, 0, {0.3f, 0.3f, 0.6f}, 0},     {{-0.3f, 0.6f, 0.4f}, 0, {-0.2f, 0.7f, 0.6f}, 0},
                {{0.6f, -0.3f, 0.4f}, 0, {0.7f, -0.2f, 0.6f}, 0}};
            auto buffer = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 bytes, D3D12_RESOURCE_STATES st, bool uav) {
                D3D12_RESOURCE_DESC d = bd;
                d.Width = bytes;
                d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
                ComPtr<ID3D12Resource> out;
                r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out));
                return out;
            };
            ComPtr<ID3D12Resource> entryBuf = buffer(up, sizeof(entries), D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   remapBuf = buffer(up, 32, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   templates = buffer(up, 512, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   instances = buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true),
                                   countsBuf = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true),
                                   commands = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true),
                                   statsBuf = buffer(def, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
            {
                void* q = nullptr;
                entryBuf->Map(0, nullptr, &q);
                std::memcpy(q, entries, sizeof(entries));
                entryBuf->Unmap(0, nullptr);
                remapBuf->Map(0, nullptr, &q);
                for (uint32_t i = 0; i < 8; ++i) static_cast<uint32_t*>(q)[i] = i;
                remapBuf->Unmap(0, nullptr);
            }
            uint32_t templateSerial = 0;
            uint64_t objectDataVa = 0;     // (the split's object data: set below; 0 before)
            auto fill_templates = [&]() {  // counts 0 (bytes 0-31), commands at 256 (a serial in their pad)
                void* q = nullptr;
                templates->Map(0, nullptr, &q);
                auto* t = static_cast<uint8_t*>(q);
                std::memset(t, 0, 512);
                ++templateSerial;
                for (uint32_t c = 0; c < 8; ++c) {
                    const uint64_t va = objectDataVa ? objectDataVa : instances->GetGPUVirtualAddress() + c * 32;
                    const uint32_t args[5] = {6, 0, 0, 0, c * 4};  // (startInstanceLocation: entry c's first)
                    std::memcpy(t + 256 + c * 32, &va, 8);
                    std::memcpy(t + 256 + c * 32 + 8, args, 20);
                    std::memcpy(t + 256 + c * 32 + 28, &templateSerial, 4);
                }
                templates->Unmap(0, nullptr);
            };
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Buffer = {0, 8, 32, D3D12_BUFFER_SRV_FLAG_NONE};
                r.device->CreateShaderResourceView(entryBuf.Get(), &sv, cpuAt(0));
                sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                r.device->CreateShaderResourceView(countsBuf.Get(), &sv, cpuAt(4));
                r.device->CreateShaderResourceView(remapBuf.Get(), &sv, cpuAt(5));
                D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Format = DXGI_FORMAT_R32_TYPELESS;
                uv.Buffer.NumElements = 1024 / 4;
                uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                r.device->CreateUnorderedAccessView(instances.Get(), nullptr, &uv, cpuAt(1));
                uv.Format = DXGI_FORMAT_UNKNOWN;
                uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(countsBuf.Get(), nullptr, &uv, cpuAt(2));
                uv.Buffer = {0, 16, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(statsBuf.Get(), nullptr, &uv, cpuAt(3));
                uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(commands.Get(), nullptr, &uv, cpuAt(6));
            }
            // ACE's visibility list, one frame of it.
            // (advance: the frame ends after it; submit false: left closed for the caller to submit)
            auto visibility = [&](bool advance = true, bool submit = true) {
                fill_templates();
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                    r.list->ResourceBarrier(1, &b);
                };
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                r.list->CopyBufferRegion(countsBuf.Get(), 0, templates.Get(), 0, 32);
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                move(commands.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                r.list->CopyBufferRegion(commands.Get(), 0, templates.Get(), 256, 256);
                move(commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                move(instances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                r.list->SetDescriptorHeaps(1, heaps);
                r.list->SetComputeRootSignature(cullRoot.Get());
                r.list->SetPipelineState(cullPso.Get());
                for (UINT t = 0; t < 4; ++t) r.list->SetComputeRootDescriptorTable(t + 1, gpuAt(t));
                uint32_t k[54] = {};
                const float one = 1.0f;
                for (int i = 0; i < 4; ++i) {
                    std::memcpy(&k[5 * i], &one, 4);       // viewProjectionTransform: identity (the left eye)
                    std::memcpy(&k[28 + 5 * i], &one, 4);  // mainViewProjectionTransform (the right eye)
                }
                k[22] = 0;  // tupleBase
                k[23] = 1;  // statsSlot
                k[49] = 1;  // dualFrustumCull
                k[52] = 1;  // carProximityCount
                r.list->SetComputeRoot32BitConstants(0, 54, k, 0);
                r.list->Dispatch(1, 1, 1);
                k[22] = 4, k[23] = 2, k[49] = 0, k[52] = 0;  // the single-frustum view: entries 4-7
                r.list->SetComputeRoot32BitConstants(0, 54, k, 0);
                r.list->Dispatch(1, 1, 1);
                D3D12_RESOURCE_BARRIER ub{};
                ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                ub.UAV.pResource = countsBuf.Get();
                r.list->ResourceBarrier(1, &ub);
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                r.list->SetComputeRootSignature(finRoot.Get());
                r.list->SetPipelineState(finPso.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(0));
                r.list->SetComputeRootDescriptorTable(1, gpuAt(4));
                r.list->SetComputeRootDescriptorTable(2, gpuAt(5));
                r.list->SetComputeRootDescriptorTable(3, gpuAt(6));
                r.list->Dispatch(1, 1, 1);
                move(commands.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                move(instances.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                r.list->Close();
                if (!submit) return;
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                if (advance) mv::frame_from(g, 1.0, 0);
            };
            struct Seen {
                mv::FocusCullCounts c;
                int errors;
            };
            auto run = [&](uint32_t proof, const mv::FocusCullTest& t, int frames, const char* what) {
                mv::set_focus_cull(1, proof, t);
                for (int f = 0; f < frames; ++f) visibility();
                return Seen{mv::focus_cull_counts(true), errors(what)};
            };
            errors("before focus cull");
            const mv::FocusCullTest plain{-1, false, 0, 0, true};
            // Two frames to learn the buffers (ours made at the game's barriers), then the identity proof.
            const Seen learn = run(1, plain, 2, "focus cull: learning its buffers");
            const uint64_t pass0 = learn.c.proofPass, check0 = learn.c.proofCheck;
            const Seen ident = run(1, plain, 3, "focus cull: proof 1");
            const bool identOk = ident.c.proofPass > pass0 && ident.c.proofCheck == check0 && ident.c.commands == 8 &&
                                 ident.c.equal == 8 && ident.c.dual > learn.c.dual && ident.c.finalizes > 0 &&
                                 ident.c.barriers > 0 && ident.c.copies > 0 && ident.errors == 0 && !ident.c.off;
            std::printf(
                "d3d12 multiview gate FC1 identity: commands=%u equal=%u proofs pass=%llu check=%llu dual=%llu "
                "finalizes=%llu barriers=%llu copies=%llu skipped=%llu errors=%d -> %s\n",
                ident.c.commands, ident.c.equal, static_cast<unsigned long long>(ident.c.proofPass - pass0),
                static_cast<unsigned long long>(ident.c.proofCheck - check0),
                static_cast<unsigned long long>(ident.c.dual), static_cast<unsigned long long>(ident.c.finalizes),
                static_cast<unsigned long long>(ident.c.barriers), static_cast<unsigned long long>(ident.c.copies),
                static_cast<unsigned long long>(ident.c.skipped), ident.errors,
                identOk ? "PASS" : "CHECK (with the game's frustums our commands differ, or the debug layer)");
            check(identOk, "focus cull: with the game's frustums our culled commands equal the game's byte for byte");
            // The focus boxes (margin 1.15): A and B as the game's, C 0, D (car proximity) as the game's, 4-7 too.
            const Seen focusRun = run(2, plain, 2, "focus cull: proof 2");
            auto counts_text = [](const mv::FocusCullCounts& c) {
                std::string t;
                for (size_t i = 0; i < c.ourCounts.size(); ++i)
                    t += (i ? " " : "") + std::to_string(c.ourCounts[i]) + "/" + std::to_string(c.gameCounts[i]);
                return t;
            };
            auto at = [](const std::vector<uint32_t>& v, size_t i) { return i < v.size() ? v[i] : 0xFFFFFFFFu; };
            const bool focusOk =
                focusRun.c.commands == 8 && focusRun.c.greater == 0 && at(focusRun.c.gameCounts, 2) == 2 &&
                at(focusRun.c.ourCounts, 2) == 0 && at(focusRun.c.ourCounts, 0) == 2 &&
                at(focusRun.c.ourCounts, 1) == at(focusRun.c.gameCounts, 1) && at(focusRun.c.gameCounts, 1) == 2 &&
                at(focusRun.c.ourCounts, 3) == 2 && at(focusRun.c.ourCounts, 4) == 2 && focusRun.errors == 0;
            std::printf(
                "d3d12 multiview gate FC1 focus: instanceCount ours/game %s; outside the box %u -> 0, straddling %u "
                "(game %u), greater=%u errors=%d -> %s\n",
                counts_text(focusRun.c).c_str(), at(focusRun.c.gameCounts, 2), at(focusRun.c.ourCounts, 1),
                at(focusRun.c.gameCounts, 1), focusRun.c.greater, focusRun.errors,
                focusOk ? "PASS" : "CHECK (an object outside the box kept, or the straddler lost)");
            check(focusOk,
                  "focus cull: an object outside the focus boxes culled, a straddler kept at the game's count");
