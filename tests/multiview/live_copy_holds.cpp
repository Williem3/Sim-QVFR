// The live eyes gate for copies out of an atlas-size texture that isn't a room, the census of copies and the
// diagnostic that logs holds without applying them.
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"
#include "multiview/dlss_root_logic.h"

namespace mv12test {

// A part of an atlas-size texture that isn't a room (a flag rooms never take) copied into an eye-size texture while
// the eyes are live. A swapchain image's part (a mirror after the eyes' frame): left as it is, the region stays, the
// line naming both sides. Control: the same texture not a swapchain image: held, the hold line naming both sides. The
// census at the launch size names the copy that would hold (control: the census off, nothing named). The diagnostic
// key (ace_multiview_live_holds_off=1): the same copy logged as not applied, the region stays. The game's per-eye round
// trip through the halves: left as given; a half not brought back: held, its writer named.
void live_copy_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    const int logAt = log_print("d3d12 multiview: live eyes", 1 << 30);  // (its lines printed when a rung fails)
    mv::live_eyes_for_tests(true);
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    auto texture = [&](UINT w, UINT h, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        const D3D12_RESOURCE_DESC td{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    w, h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
            D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
        ComPtr<ID3D12Resource> t;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, state, nullptr, IID_PPV_ARGS(&t));
        return t;
    };
    // (simultaneous access: not a room flag, so the atlas-size texture is made as asked)
    ComPtr<ID3D12Resource> atlas =
        texture(kAtlasW, kEye, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12Resource> eye = texture(kEye, kEye, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    const bool made = atlas && eye && !mv::is_room(atlas.Get());
    auto copy = [&]() {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION from{atlas.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            into{eye.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        from.SubresourceIndex = into.SubresourceIndex = 0;
        const D3D12_BOX left{0, 0, 0, kEye, kEye, 1};  // (the left eye's part)
        r.list->CopyTextureRegion(&into, 0, 0, 0, &from, &left);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto frames = [&](double share) {
        mv::set_eye_region(share, share);
        for (int i = 0; i < 6; ++i) {
            mv::frame_from(g, 3.0, 0);
            copy();
        }
        mv::frame_from(g, 3.0, 0);
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW && st.liveW < st.launchW;
    };
    char from[48], into[48];
    std::snprintf(from, sizeof(from), "from %p %ux%u fmt 28", static_cast<void*>(atlas.Get()), kAtlasW, kEye);
    std::snprintf(into, sizeof(into), "into %p %ux%u fmt 28", static_cast<void*>(eye.Get()), kEye, kEye);
    auto names = [&](const std::string& line) {
        return line.find(from) != std::string::npos && line.find(into) != std::string::npos &&
               line.find("box 0,0-64,64") != std::string::npos;
    };
    mv::LiveRule other;  // (rules given, none for a pass here)
    other.stage = mv::kLiveStageCs;
    other.shader = 0x5678;
    other.rows = 1;
    mv::set_live_constants({other});
    mv::set_focus_textures(true);
    mv::focus_textures_settle_ms(0);
    mv::live_eyes_settle(1);
    // The census at the launch size: off, nothing named; on, the copy named with both sides, nothing held.
    {
        mv::set_eye_region(1, 1);
        mv::set_live_census(false);
        for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), copy();
        const bool offNamed = names(log_last_here("census: would hold: a copy"));
        mv::set_live_census(true);
        for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), copy();
        mv::frame_from(g, 3.0, 0);
        const bool named = names(log_last_here("census: would hold: a copy"));
        const int hold = mv::live_eyes_state().hold;
        const bool cok = made && named && hold == 0 && !offNamed;
        std::printf("d3d12 multiview gate live-census copies: at the launch size, named=%d, hold=%d -> %s\n",
                    named ? 1 : 0, hold, cok ? "PASS" : "CHECK");
        check(cok, "live census: a copy that would hold named at the launch size with both sides");
        std::printf("d3d12 multiview gate live-census copies control: the census off, named=%d -> %s\n",
                    offNamed ? 1 : 0, !offNamed ? "FAIL as it must" : "CHECK");
        check(!offNamed, "live census: the control: off, no copy is named");
        mv::set_live_census(false);
    }
    // A swapchain image's part: a mirror, the region stays.
    const int chainKey = 0;
    ID3D12Resource* const image = atlas.Get();
    mv::swapchain_images(&chainKey, &image, 1);
    const bool chainLive = frames(0.75);
    const bool chainSaid =
        names(log_last_here("a part of a swapchain image copied out (not an eye's input")) &&
        log_last_here("a part of a swapchain image copied out").find("a swapchain image)") != std::string::npos;
    const bool chainOk = made && chainLive && chainSaid;
    std::printf(
        "d3d12 multiview gate live-copy swapchain: a swapchain image's part into an eye-size texture: live=%d, "
        "named=%d -> %s\n",
        chainLive ? 1 : 0, chainSaid ? 1 : 0, chainOk ? "PASS" : "CHECK");
    check(chainOk, "live copy: a swapchain image's part copied out leaves the region live");
    // Control: not a swapchain image: an eye's input, held, the hold line naming both sides.
    mv::swapchain_gone(&chainKey);
    mv::set_live_constants({other});
    const bool heldLive = frames(0.6);
    const bool heldNamed = names(log_last_here("copied out into an eye-size texture (an eye's input"));
    std::printf("d3d12 multiview gate live-copy swapchain control: not a swapchain image, live=%d, named=%d -> %s\n",
                heldLive ? 1 : 0, heldNamed ? 1 : 0, !heldLive && heldNamed ? "FAIL as it must" : "CHECK");
    check(!heldLive && heldNamed, "live copy: the control: an eye's input copied by part holds, both sides named");
    // The diagnostic: the same hold logged as not applied, the region stays.
    mv::set_live_holds_off(true);
    mv::set_live_constants({other});
    const bool offLive = frames(0.75);
    const std::string notApplied = log_last_here("hold not applied (ace_multiview_live_holds_off=1");
    const bool offSaid = names(notApplied) && !log_last_here("live eyes: holds not applied").empty();
    const bool offOk = offLive && offSaid;
    std::printf("d3d12 multiview gate live-holds off: the same copy, live=%d, logged not applied=%d -> %s\n",
                offLive ? 1 : 0, offSaid ? 1 : 0, offOk ? "PASS" : "CHECK");
    check(offOk, "live holds off: a pass's hold is logged and not applied");
    mv::set_live_holds_off(false);
    // ACE's per-eye upscale: each half of an atlas-size texture that isn't a room copied into an eye-size input, its
    // eye-size result copied back at the same half of another (the post chain's colour): an identity in the atlas's
    // coordinates, the eyes' packed regions carried where they lie. Left as given, the region stays, nothing moved.
    // Control: no result copied back (the halves' destination unknown): an eye's input, held.
    ComPtr<ID3D12Resource> back =
        texture(kAtlasW, kEye, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12Resource> result =
        texture(kEye, kEye, D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                D3D12_RESOURCE_STATE_COMMON);
    const bool backMade = back && result && !mv::is_room(back.Get());
    auto halves = [&](bool copyBack) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION from{atlas.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            into{eye.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            out{result.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            post{back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        from.SubresourceIndex = into.SubresourceIndex = out.SubresourceIndex = post.SubresourceIndex = 0;
        const D3D12_BOX right{kEye, 0, 0, 2 * kEye, kEye, 1};
        r.list->CopyTextureRegion(&into, 0, 0, 0, &from, &right);
        if (copyBack) r.list->CopyTextureRegion(&post, kEye, 0, 0, &out, nullptr);  // (the result at its half)
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto halvesFrames = [&](double share, bool copyBack) {
        mv::set_eye_region(share, share);
        for (int i = 0; i < 6; ++i) {
            mv::frame_from(g, 3.0, 0);
            halves(copyBack);
        }
        mv::frame_from(g, 3.0, 0);
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW && st.liveW < st.launchW;
    };
    char halfNeedle[80];
    std::snprintf(halfNeedle, sizeof(halfNeedle), "a half of %p copied into an eye-size texture, left as the game",
                  static_cast<void*>(atlas.Get()));
    mv::set_eye_region(1, 1);  // (the launch size first, as a game runs before live periphery is asked)
    for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), halves(true);
    mv::set_live_constants({other});
    const bool halfLive = halvesFrames(0.75, true);
    const std::string halfLine = log_last_here(halfNeedle);
    const bool halfAsGiven = halfLine.find("box 64,0-128,64 at 0,0") != std::string::npos;  // (not moved)
    const bool carriedOk = backMade && halfLive && halfAsGiven;
    std::printf(
        "d3d12 multiview gate live-copy halves: each half out, its result back at the same half: live=%d, left as "
        "given=%d -> %s\n",
        halfLive ? 1 : 0, halfAsGiven ? 1 : 0, carriedOk ? "PASS" : "CHECK");
    check(carriedOk, "live copy: the game's per-eye round trip through the halves is left as given, the region stays");
    mv::set_live_constants({other});
    const bool staleLive = halvesFrames(0.6, false);
    const bool staleSaid = !log_last_here("no eye-size result copied back at a half").empty();
    std::printf("d3d12 multiview gate live-copy halves control: no result copied back, live=%d, said=%d -> %s\n",
                staleLive ? 1 : 0, staleSaid ? 1 : 0, !staleLive && staleSaid ? "FAIL as it must" : "CHECK");
    check(!staleLive && staleSaid, "live copy: the control: halves with no result copied back hold");
    // One evaluation's inputs consistent: its colour an atlas half (a whole copy of the room into a texture that isn't
    // one, then each half out) and its depth a half of the room itself, the results copied back at their halves: each
    // eye-size input texel for texel the room's half as the room holds it (the eyes packed in it), at a share below
    // and above 50%. Control: no result copied back: the depth copy moved to its eye's region, cleared outside.
    ComPtr<ID3D12Resource> depthRoom =
        make_filled(r, DXGI_FORMAT_R8G8B8A8_UNORM, kAtlasW, kEye, 4, [](UINT x, UINT y, uint8_t* p) {
            p[0] = static_cast<uint8_t>(x), p[1] = static_cast<uint8_t>(y), p[2] = static_cast<uint8_t>(3 * x + y),
            p[3] = 255;
        });
    ComPtr<ID3D12Resource> inC[2], inD[2];
    for (int e = 0; e < 2; ++e) {
        inC[e] = texture(kEye, kEye, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        inD[e] = texture(kEye, kEye, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    const bool inputsMade = depthRoom && mv::is_room(depthRoom.Get()) && inC[1] && inD[1];
    bool roomReadable = false;
    auto inputs = [&](bool copyBack) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        if (!roomReadable) {  // (made in the copy destination state: a copy source from here on)
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {depthRoom.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            roomReadable = true;
        }
        D3D12_TEXTURE_COPY_LOCATION roomAt{depthRoom.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            atlasAt{atlas.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            out{result.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            post{back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        roomAt.SubresourceIndex = atlasAt.SubresourceIndex = out.SubresourceIndex = post.SubresourceIndex = 0;
        r.list->CopyTextureRegion(&atlasAt, 0, 0, 0, &roomAt, nullptr);  // (the colour: the room copied whole)
        D3D12_RESOURCE_BARRIER rb{};
        rb.Transition = {atlas.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &rb);
        for (UINT e = 0; e < 2; ++e) {
            const D3D12_BOX half{e * kEye, 0, 0, (e + 1) * kEye, kEye, 1};
            D3D12_TEXTURE_COPY_LOCATION c{inC[e].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                d{inD[e].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            c.SubresourceIndex = d.SubresourceIndex = 0;
            r.list->CopyTextureRegion(&c, 0, 0, 0, &atlasAt, &half);
            r.list->CopyTextureRegion(&d, 0, 0, 0, &roomAt, &half);
            if (copyBack) r.list->CopyTextureRegion(&post, e * kEye, 0, 0, &out, nullptr);
        }
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    // (each input against its half of the room as made: wrong texels, colour and depth)
    auto inputsWrong = [&](int& colourWrong, int& depthWrong) {
        UINT w = 0, h = 0;
        colourWrong = depthWrong = 0;
        for (int e = 0; e < 2; ++e) {
            const std::vector<uint8_t> c = read_sub0(r, inC[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST, 4, w, h),
                                       d = read_sub0(r, inD[e].Get(), D3D12_RESOURCE_STATE_COPY_DEST, 4, w, h);
            for (UINT y = 0; y < kEye && c.size() >= size_t(kEye) * kEye * 4; ++y)
                for (UINT x = 0; x < kEye; ++x) {
                    const UINT ax = e * kEye + x;
                    const uint8_t want[3] = {static_cast<uint8_t>(ax), static_cast<uint8_t>(y),
                                             static_cast<uint8_t>(3 * ax + y)};
                    const uint8_t* pc = &c[(size_t(y) * kEye + x) * 4];
                    const uint8_t* pd = &d[(size_t(y) * kEye + x) * 4];
                    colourWrong += std::memcmp(pc, want, 3) ? 1 : 0;
                    depthWrong += std::memcmp(pd, want, 3) ? 1 : 0;
                }
        }
    };
    mv::set_eye_region(1, 1);  // (the launch size first: the round trip seen before live periphery is asked)
    for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), inputs(true);
    int consistentWrong = 0;
    bool inputsLive = true;
    for (const double share : {0.4, 0.75}) {
        mv::set_live_constants({other});
        mv::set_eye_region(share, share);
        for (int i = 0; i < 6; ++i) mv::frame_from(g, 3.0, 0), inputs(true);
        const mv::LiveEyesState st = mv::live_eyes_state();
        inputsLive = inputsLive && st.hold == 0 && st.liveW && st.liveW < st.launchW;
        int cw = 0, dw = 0;
        inputsWrong(cw, dw);
        consistentWrong += cw + dw;
        std::printf("     inputs at %.0f%%: live=%d colour wrong=%d depth wrong=%d\n", share * 100,
                    st.hold == 0 && st.liveW < st.launchW ? 1 : 0, cw, dw);
    }
    const bool inputsOk = inputsMade && inputsLive && consistentWrong == 0;
    std::printf(
        "d3d12 multiview gate live-copy inputs: colour and depth halves as the room holds them at 40%% and 75%%: "
        "live=%d, wrong texels=%d of %d -> %s\n",
        inputsLive ? 1 : 0, consistentWrong, 2 * 2 * 2 * kEye * kEye, inputsOk ? "PASS" : "CHECK");
    check(inputsOk, "live copy: one evaluation's colour and depth are the same halves, as the room holds them");
    // Control: no result copied back for two frames: the depth half moved to its eye's region (cleared outside).
    mv::set_live_constants({other});
    mv::set_eye_region(0.6, 0.6);
    for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0), inputs(false);
    int ctrlColour = 0, ctrlDepth = 0;
    inputsWrong(ctrlColour, ctrlDepth);
    std::printf("d3d12 multiview gate live-copy inputs control: no result copied back, depth wrong=%d -> %s\n",
                ctrlDepth, ctrlDepth > 0 ? "FAIL as it must" : "CHECK");
    check(ctrlDepth > 0, "live copy: the control: without the round trip the depth half is moved");
    // An atlas-size texture that isn't a room written this frame by a dispatch its rules cut to the region (ACE's
    // VelocityAndDepthPacking: its vectors through a UAV), a transition ending the write, then the right eye's half
    // copied out with no result copied back: held, the line naming that writer. Control: no write of it this frame:
    // held, the line saying no writer was seen.
    constexpr char kPackCs[] = R"(
cbuffer C : register(b0) { float4 rcp; };
RWTexture2D<float4> u : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { u[id.xy] = float4((id.xy + 0.5) * rcp.xy, 0.25, 1); })";
    std::string err;
    const auto packCs = dxil::compile_hlsl(kPackCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &uavRange};
    const std::vector<uint8_t> rootBlob = serialize({2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> packRoot;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&packRoot));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
    cpd.pRootSignature = packRoot.Get();
    cpd.CS = {packCs.data(), packCs.size()};
    ComPtr<ID3D12PipelineState> packPso;
    r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&packPso));
    const uint64_t packHash = mv::live_hash(packCs.data(), packCs.size());
    ComPtr<ID3D12Resource> packed = texture(
        kAtlasW, kEye, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
        D3D12_RESOURCE_STATE_COMMON);
    const D3D12_HEAP_PROPERTIES upHeap{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC cbDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> packCb;
    r.device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                      nullptr, IID_PPV_ARGS(&packCb));
    ComPtr<ID3D12DescriptorHeap> uavHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC uhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&uhd, IID_PPV_ARGS(&uavHeap));
    if (packed)
        r.device->CreateUnorderedAccessView(packed.Get(), nullptr, nullptr,
                                            uavHeap->GetCPUDescriptorHandleForHeapStart());
    const bool packMade = packPso && packed && !mv::is_room(packed.Get());
    // (write: the dispatch, then a transition out of the UAV state ending its write; else no write this frame)
    auto packedCopy = [&](bool write) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), packPso.Get());
        if (write) {
            ID3D12DescriptorHeap* heaps[] = {uavHeap.Get()};
            r.list->SetDescriptorHeaps(1, heaps);
            r.list->SetComputeRootSignature(packRoot.Get());
            r.list->SetComputeRootConstantBufferView(0, packCb->GetGPUVirtualAddress());
            r.list->SetComputeRootDescriptorTable(1, uavHeap->GetGPUDescriptorHandleForHeapStart());
            r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {packed.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION from{packed.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            into{eye.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        from.SubresourceIndex = into.SubresourceIndex = 0;
        const D3D12_BOX right{kEye, 0, 0, 2 * kEye, kEye, 1};
        r.list->CopyTextureRegion(&into, 0, 0, 0, &from, &right);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto packedFrames = [&](double share, bool write) {
        mv::set_eye_region(share, share);
        for (int i = 0; i < 6; ++i) {
            mv::frame_from(g, 3.0, 0);
            packedCopy(write);
        }
        mv::frame_from(g, 3.0, 0);
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW && st.liveW < st.launchW;
    };
    mv::LiveRule keepPack = other;  // (its rules: groups cut by the share, nothing patched)
    keepPack.shader = packHash;
    keepPack.op = mv::kLiveKeep;
    mv::set_live_constants({keepPack});
    const bool packLive = packedFrames(0.75, true);
    const bool packNamed =
        log_last_here("copied out into an eye-size texture").find("its writer this frame: pipeline") !=
            std::string::npos &&
        log_last_here("its writer this frame: pipeline").find("(its rules cut it to the region)") != std::string::npos;
    const bool packOk = packMade && !packLive && packNamed;
    std::printf(
        "d3d12 multiview gate live-copy written: a ruled dispatch's UAV write ended by a transition, then the right "
        "eye's half: live=%d, its writer named=%d -> %s\n",
        packLive ? 1 : 0, packNamed ? 1 : 0, packOk ? "PASS" : "CHECK");
    check(packOk, "live copy: an atlas half with no result copied back holds, the line naming its writer");
    mv::set_live_constants({keepPack});
    const bool unseenLive = packedFrames(0.75, false);
    const bool unseenSaid = !log_last_here("no writer seen this frame").empty();
    std::printf(
        "d3d12 multiview gate live-copy written control: not written this frame, live=%d, said no writer=%d -> %s\n",
        unseenLive ? 1 : 0, unseenSaid ? 1 : 0, !unseenLive && unseenSaid ? "FAIL as it must" : "CHECK");
    check(!unseenLive && unseenSaid,
          "live copy: the control: a texture not written this frame holds, the line says so");
    if (!made || !chainOk || heldLive || !offOk || !carriedOk || staleLive || !inputsOk || !packOk || unseenLive)
        log_print("d3d12 multiview: live eyes", logAt);
    errors("live copy");
    mv::set_live_constants({});
    mv::set_eye_region(1, 1);
    mv::frame_from(g, 3.0, 0);
    mv::set_focus_textures(false);
    mv::frame_from(g, 1.0, 0);
    mv::live_eyes_settle(30);
    mv::live_eyes_for_tests(false);
}

}  // namespace mv12test
