// The live eyes gate for copies out of an atlas-size texture that isn't a room, the census of copies and the
// diagnostic that logs holds without applying them.
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/warp_shared_logic.h"

namespace mv12test {

// A part of an atlas-size texture that isn't a room (a flag rooms never take) copied into an eye-size texture while
// the eyes are live. A swapchain image's part (a mirror after the eyes' frame): left as it is, the region stays, the
// line naming both sides. Control: the same texture not a swapchain image: held, the hold line naming both sides. The
// census at the launch size names the copy that would hold (control: the census off, nothing named). The diagnostic
// key (ace_multiview_live_holds_off=1): the same copy logged as not applied, the region stays. A whole copy of a room
// this frame, then an eye's half: moved as the room's.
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
    // An atlas-size texture that is a whole copy of a room this frame (ACE's upscaler inputs: CopyTextureRegion for
    // its colour, CopyResource for its vectors), then the right eye's half copied out: moved as the room's (the eye's
    // region at e x the live width), the region stays. Control: no whole copy for two frames: an eye's input, held.
    ComPtr<ID3D12Resource> room =
        texture(kAtlasW, kEye, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12Resource> carried =
        texture(kAtlasW, kEye, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
    const bool carriedMade = room && carried && mv::is_room(room.Get()) && !mv::is_room(carried.Get());
    // (whole: 0 none, 1 CopyTextureRegion, 2 CopyResource; then the right eye's half into the eye-size texture)
    auto carriedCopy = [&](int whole) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION from{room.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            mid{carried.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            into{eye.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        from.SubresourceIndex = mid.SubresourceIndex = into.SubresourceIndex = 0;
        if (whole == 1) r.list->CopyTextureRegion(&mid, 0, 0, 0, &from, nullptr);
        if (whole == 2) r.list->CopyResource(carried.Get(), room.Get());
        if (whole) {  // (written as a copy's destination, then read as a copy's source on the same list)
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {carried.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
        }
        const D3D12_BOX right{kEye, 0, 0, 2 * kEye, kEye, 1};
        r.list->CopyTextureRegion(&into, 0, 0, 0, &mid, &right);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto carriedFrames = [&](double share, int whole) {
        mv::set_eye_region(share, share);
        for (int i = 0; i < 6; ++i) {
            mv::frame_from(g, 3.0, 0);
            carriedCopy(whole);
        }
        mv::frame_from(g, 3.0, 0);
        const mv::LiveEyesState st = mv::live_eyes_state();
        return st.hold == 0 && st.liveW && st.liveW < st.launchW;
    };
    char carriedNeedle[96];
    std::snprintf(carriedNeedle, sizeof(carriedNeedle), "a part of %p (a whole copy of room %p this frame)",
                  static_cast<void*>(carried.Get()), static_cast<void*>(room.Get()));
    // (the right eye's region: from x = the live width, its size the live eye's, into the texture's top left)
    auto moved_box = [&]() {
        const mv::LiveEyesState st = mv::live_eyes_state();
        char want[64];
        std::snprintf(want, sizeof(want), "box %u,0-%u,%u to 0,0", st.liveW, 2 * st.liveW, st.liveH);
        return log_last_here(carriedNeedle).find(want) != std::string::npos;
    };
    mv::set_live_constants({other});
    const bool regionLive = carriedFrames(0.75, 1);
    const bool regionMoved = moved_box();
    mv::set_live_constants({other});
    const bool resourceLive = carriedFrames(0.5, 2);
    const bool resourceMoved = moved_box();
    const bool carriedOk = carriedMade && regionLive && regionMoved && resourceLive && resourceMoved;
    std::printf(
        "d3d12 multiview gate live-copy carried: a whole copy of a room, then the right eye's half: by "
        "CopyTextureRegion live=%d moved=%d, by CopyResource live=%d moved=%d -> %s\n",
        regionLive ? 1 : 0, regionMoved ? 1 : 0, resourceLive ? 1 : 0, resourceMoved ? 1 : 0,
        carriedOk ? "PASS" : "CHECK");
    check(carriedOk, "live copy: a room's whole copy's eye half moves as the room's, the region stays");
    mv::set_live_constants({other});
    const bool staleLive = carriedFrames(0.75, 0);
    std::printf("d3d12 multiview gate live-copy carried control: no whole copy in the frame, live=%d -> %s\n",
                staleLive ? 1 : 0, !staleLive ? "FAIL as it must" : "CHECK");
    check(!staleLive, "live copy: the control: without the frame's whole copy the eye's input holds");
    if (!made || !chainOk || heldLive || !offOk || !carriedOk || staleLive)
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
