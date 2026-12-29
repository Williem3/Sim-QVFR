// [experiment] multiview_focus_mask: the focus views' corners at the near depth after the game's focus depth clear, and
// focus AA's copies filled there before the upscaler.
#include "multiview/live_consts_dispatch.h"
#include "multiview/logic_pure.h"
#include "multiview/dlss_root_logic.h"
#include "engine/focus_corners_logic.h"

namespace mv12test {

namespace {

// Subresource `sub` of `t` (resting in `state`) as bytes, row by row (`rowBytes` a row), through a readback buffer.
std::vector<uint8_t> read_sub(Run& r, ID3D12Resource* t, UINT sub, D3D12_RESOURCE_STATES state, UINT& w, UINT& h,
                              UINT& rowBytes) {
    const D3D12_RESOURCE_DESC d = t->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row = 0, total = 0;
    // (subresource 0's footprint: a room's GetDesc says one slice, its slices are the same size)
    D3D12_RESOURCE_DESC one = d;
    one.DepthOrArraySize = 1;
    r.device->GetCopyableFootprints(&one, 0, 1, 0, &fp, &rows, &row, &total);
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    if (total == UINT64_MAX ||
        FAILED(r.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&back)))) {
        std::printf("note focus-corners: no readback for subresource %u (%llu bytes)\n", sub,
                    static_cast<unsigned long long>(total));
        return {};
    }
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    r.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = sub;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    r.list->ResourceBarrier(1, &b);
    r.list->Close();
    ID3D12CommandList* ls[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, ls);
    r.wait();
    w = static_cast<UINT>(d.Width), h = d.Height, rowBytes = static_cast<UINT>(row);
    std::vector<uint8_t> out(size_t(row) * rows);
    uint8_t* p = nullptr;
    if (FAILED(back->Map(0, nullptr, reinterpret_cast<void**>(&p))) || !p) return {};
    for (UINT y = 0; y < rows; ++y) std::memcpy(&out[size_t(y) * row], p + size_t(y) * fp.Footprint.RowPitch, row);
    back->Unmap(0, nullptr);
    return out;
}
// Bytes into subresource 0 of `t` (in COPY_DEST, left in `after`), row by row.
void write_sub(Run& r, ID3D12Resource* t, const std::vector<uint8_t>& bytes, UINT rowBytes,
               D3D12_RESOURCE_STATES after) {
    const D3D12_RESOURCE_DESC d = t->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row = 0, total = 0;
    r.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row, &total);
    const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> buf;
    if (total == UINT64_MAX ||
        FAILED(r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&buf))))
        return;
    uint8_t* p = nullptr;
    if (FAILED(buf->Map(0, nullptr, reinterpret_cast<void**>(&p))) || !p) return;
    for (UINT y = 0; y < rows; ++y)
        std::memcpy(p + size_t(y) * fp.Footprint.RowPitch, &bytes[size_t(y) * rowBytes],
                    std::min<UINT64>(row, rowBytes));
    buf->Unmap(0, nullptr);
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{buf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, 0, D3D12_RESOURCE_STATE_COPY_DEST, after};
    r.list->ResourceBarrier(1, &b);
    r.list->Close();
    ID3D12CommandList* ls[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, ls);
    r.wait();
}
ComPtr<ID3D12Resource> tex(Run& r, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES state, UINT samples = 1, const D3D12_CLEAR_VALUE* cv = nullptr) {
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    w, h, 1, 1, f, {samples, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
    ComPtr<ID3D12Resource> t;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, state, cv, IID_PPV_ARGS(&t));
    return t;
}

// The rectangles and the fill's sources on the CPU: radius 0 gives none; every texel of a rectangle lies more than
// the margin outside the rounded box; every masked texel's source is drawn (not masked) and never more than the margin
// outside. Control: the rectangles for margin 0 reach texels within 16 of the edge.
void corner_logic_checks() {
    const simqvfr::FocusArea plain = simqvfr::focus_area_from({}, 0.0), round = simqvfr::focus_area_from({}, 1.0);
    const uint32_t w = 256, h = 192, m = 16;
    const auto none = mv::focus_corner_rects(plain, w, h, m), rects = mv::focus_corner_rects(round, w, h, m);
    const mv::CornerShape c = mv::corner_shape(1.0f, w, h);
    int inside = 0, masked = 0, badSource = 0;
    for (const mv::CornerRect& q : rects)
        for (uint32_t y = q.t; y < q.b; ++y)
            for (uint32_t x = q.l; x < q.r; ++x) {
                ++masked;
                inside += mv::corner_outside(c, (x + 0.5) / w, (y + 0.5) / h) * std::min(w, h) <= m ? 1 : 0;
                uint32_t sx = 0, sy = 0;
                mv::corner_fill_source(c, w, h, m, x, y, sx, sy);
                const double o = mv::corner_outside(c, (sx + 0.5) / w, (sy + 0.5) / h) * std::min(w, h);
                badSource += mv::corner_masked(c, w, h, m, sx, sy) || o > m ? 1 : 0;
            }
    const bool margins = mv::focus_corner_margin(0, 1.0) == 16 && mv::focus_corner_margin(4, 0.25) == 8 &&
                         mv::focus_corner_margin(40, 2.0) == 40 && mv::focus_corner_margin(0, 2.5) == 40;
    const bool ok = none.empty() && !rects.empty() && masked > 0 && inside == 0 && badSource == 0 && margins &&
                    mv::focus_corner_near(0.0f) == 1.0f && mv::focus_corner_near(1.0f) == 0.0f &&
                    mv::focus_corner_near(0.5f) < 0;
    std::printf(
        "d3d12 multiview gate focus-corners logic: radius 0 rects=%zu; radius 100%% at %ux%u margin %u: %zu rects, %d "
        "texels, within the margin %d, sources masked or past the margin %d; margins (16 floor, reach 8) %d -> %s\n",
        none.size(), w, h, m, rects.size(), masked, inside, badSource, margins ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "focus corners: whole cells past the margin only, every fill source drawn");
    int near0 = 0;
    for (const mv::CornerRect& q : mv::focus_corner_rects(round, w, h, 0))
        for (uint32_t y = q.t; y < q.b; ++y)
            for (uint32_t x = q.l; x < q.r; ++x)
                near0 += mv::corner_outside(c, (x + 0.5) / w, (y + 0.5) / h) * std::min(w, h) <= m ? 1 : 0;
    std::printf("d3d12 multiview gate focus-corners logic control: margin 0, texels within 16 of the edge %d -> %s\n",
                near0, near0 > 0 ? "FAIL as it must" : "CHECK");
    check(near0 > 0, "focus corners: the control: without the margin the mask reaches texels next to the edge");
}

}  // namespace

// The real hook on WARP, the fixture's eye (64 a side), box 100%, density 1: focus views 64 x 64 in slice 1, the margin
// set to 1 texel for the test (the 16 eye texels' floor covers corners this small; the floor is the logic's): the
// game's whole clear of an atlas depth room (reversed: 0; normal: 1; a 4-sample room) makes the core clear slice 1 and
// then the corners at the near value. Read back: the corner texels at the near value, every other texel the clear's,
// the same bytes as with the mask off; a depth-tested draw over that depth leaves the corners unshaded. Radius 0: no
// clear of the corners. Then the fill on copies of the test's own: no dark or near texel left in the corners, the rest
// byte-identical; control: without the fill, the corners stay dark and near.
void focus_corners_gate(Run& r, const mv::Geometry& g, const std::function<int(const char*)>& errors) {
    corner_logic_checks();
    mv::Geometry big = g;
    big.box = big.boxY = 1.0;
    for (auto& c : big.centre) c[0] = c[1] = 0;
    constexpr uint32_t kView = kEye, kSlice = kAtlasW;  // (one focus view; the slice holds both side by side)
    const bool texturesBefore = mv::focus_textures_on_for_tests();
    mv::set_focus_textures(false);
    mv::focus_mask_for_tests(true);
    mv::focus_corners_filled_for_tests(true, true);  // (each eye's fill taken as done: the clear's own rule)
    mv::focus_corners_margin_for_tests(1);
    mv::set_focus_corners(true, 1.0f, 0, nullptr, 16);
    for (int i = 0; i < 3; ++i) mv::frame_from(big, 1.0, 0);
    ComPtr<ID3D12DescriptorHeap> dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4};
    r.device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsvs));
    const UINT dstep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    // One clear of a fresh room, slice 1 read back as floats a texel.
    auto cleared = [&](float clear, UINT samples, int slot, std::vector<float>& slice1, uint64_t& clears) {
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT;
        cv.DepthStencil.Depth = clear;
        ComPtr<ID3D12Resource> room =
            tex(r, kSlice, kView, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, samples, &cv);
        if (!room || !mv::is_room(room.Get())) return false;  // (no slice 1: never past its subresources)
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv{dsvs->GetCPUDescriptorHandleForHeapStart().ptr + slot * dstep};
        r.device->CreateDepthStencilView(room.Get(), &dv, dsv);
        uint64_t c0 = 0, f0 = 0, x0 = 0, c1 = 0;
        mv::focus_corners_counts(c0, f0, x0);
        mv::frame_from(big, 1.0, 0);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, clear, 0, 0, nullptr);
        r.list->Close();
        ID3D12CommandList* ls[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, ls);
        r.wait();
        mv::focus_corners_counts(c1, f0, x0);
        clears = c1 - c0;
        if (samples > 1) return true;  // (a multisampled depth isn't read back: its clear counted)
        UINT w = 0, h = 0, row = 0;
        const std::vector<uint8_t> bytes = read_sub(r, room.Get(), 1, D3D12_RESOURCE_STATE_DEPTH_WRITE, w, h, row);
        slice1.assign(size_t(w) * h, 0);
        for (UINT y = 0; y < h && bytes.size() >= size_t(row) * h; ++y)
            std::memcpy(&slice1[size_t(y) * w], &bytes[size_t(y) * row], w * 4);
        return !slice1.empty();
    };
    const simqvfr::FocusArea round = simqvfr::focus_area_from({}, 1.0);
    const uint32_t margin = 1;  // (the test's: focus_corners_margin_for_tests)
    const auto rects = mv::focus_corner_rects(round, kView, kView, margin);
    std::vector<uint8_t> inRect(size_t(kSlice) * kView, 0);
    for (int e = 0; e < 2; ++e)
        for (const mv::CornerRect& q : rects)
            for (uint32_t y = q.t; y < q.b; ++y)
                for (uint32_t x = q.l; x < q.r; ++x) inRect[size_t(y) * kSlice + x + e * kView] = 1;
    // (the slice's texels against the expectation: near in the rectangles, `clear` elsewhere)
    auto wrong = [&](const std::vector<float>& s, float clear, bool masked) {
        int n = 0;
        for (size_t i = 0; i < s.size() && i < inRect.size(); ++i)
            n += s[i] != (masked && inRect[i] ? 1.0f - clear : clear) ? 1 : 0;
        return s.size() == inRect.size() ? n : -1;
    };
    std::vector<float> rev, norm, off, plain;
    uint64_t revClears = 0, normClears = 0, offClears = 0, plainClears = 0, msClears = 0;
    const bool madeRev = cleared(0.0f, 1, 0, rev, revClears), madeNorm = cleared(1.0f, 1, 1, norm, normClears);
    std::vector<float> ms;
    const bool madeMs = cleared(0.0f, 4, 2, ms, msClears);
    const int clearErrors = errors("focus corners clears");
    mv::focus_mask_for_tests(false);
    cleared(0.0f, 1, 3, off, offClears);
    mv::focus_mask_for_tests(true);
    mv::set_focus_corners(true, 0.0f, 0, nullptr, 16);  // (radius 0: the plain box)
    cleared(0.0f, 1, 3, plain, plainClears);
    mv::set_focus_corners(true, 1.0f, 0, nullptr, 16);
    int sameOutside = 0;  // (texels outside the rectangles that differ from the mask off)
    for (size_t i = 0; i < rev.size() && i < off.size(); ++i) sameOutside += !inRect[i] && rev[i] != off[i] ? 1 : 0;
    const bool clearOk = !rects.empty() && madeRev && madeNorm && madeMs && revClears == 1 && normClears == 1 &&
                         msClears == 1 && wrong(rev, 0.0f, true) == 0 && wrong(norm, 1.0f, true) == 0 &&
                         sameOutside == 0 && plainClears == 0 && wrong(plain, 0.0f, false) == 0 && clearErrors == 0;
    std::printf(
        "d3d12 multiview gate focus-corners clear: %zu rects a view (margin %u); reversed: clears %llu, texels off %d; "
        "normal: clears %llu, off %d; 4 samples: clears %llu; outside the corners unlike the mask off %d; radius 0: "
        "clears %llu, off %d; debug errors %d -> %s\n",
        rects.size(), margin, static_cast<unsigned long long>(revClears), wrong(rev, 0.0f, true),
        static_cast<unsigned long long>(normClears), wrong(norm, 1.0f, true), static_cast<unsigned long long>(msClears),
        sameOutside, static_cast<unsigned long long>(plainClears), wrong(plain, 0.0f, false), clearErrors,
        clearOk ? "PASS" : "CHECK");
    check(clearOk, "focus corners: near depth in the corners after the focus clear, the rest as without the mask");
    std::printf(
        "d3d12 multiview gate focus-corners clear control: the mask off, clears %llu, corners at near %d -> %s\n",
        static_cast<unsigned long long>(offClears), wrong(off, 0.0f, true) == 0 ? 1 : 0,
        offClears == 0 && wrong(off, 0.0f, true) != 0 ? "FAIL as it must" : "CHECK");
    check(offClears == 0 && wrong(off, 0.0f, true) != 0, "focus corners: the control: the mask off, no near corner");
    // Per eye: the right eye's last fill failed: its corners left at the clear, the left eye's at the near value.
    // And the frame's own shape: the radius moved to 50% after the frame was made, before its list's clear: the clear
    // takes the frame's 100% (control: against the live 50%'s rectangles it differs).
    std::vector<float> oneEye, moved;
    uint64_t oneClears = 0, movedClears = 0;
    mv::focus_corners_filled_for_tests(true, false);
    cleared(0.0f, 1, 3, oneEye, oneClears);
    mv::focus_corners_filled_for_tests(true, true);
    int leftWrong = 0, rightWrong = 0;
    for (size_t i = 0; i < oneEye.size() && i < inRect.size(); ++i) {
        const bool right = i % kSlice >= kView;
        const float want = !right && inRect[i] ? 1.0f : 0.0f;
        (right ? rightWrong : leftWrong) += oneEye[i] != want ? 1 : 0;
    }
    const bool eyeOk = oneClears == 1 && oneEye.size() == inRect.size() && leftWrong == 0 && rightWrong == 0;
    std::printf(
        "d3d12 multiview gate focus-corners per eye: the right eye's fill failed: left texels off %d, right texels "
        "off %d (its corners at the clear) -> %s\n",
        leftWrong, rightWrong, eyeOk ? "PASS" : "CHECK");
    check(eyeOk, "focus corners: an eye whose fill failed keeps its corners at the clear");
    {
        // (the frame made at 100%, the shape moved live to 50% before the list's clear: cleared() makes a frame
        // first, so this case records its clear with no frame between)
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT;
        ComPtr<ID3D12Resource> room =
            tex(r, kSlice, kView, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, 1, &cv);
        if (room && mv::is_room(room.Get())) {
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = DXGI_FORMAT_D32_FLOAT;
            dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            const D3D12_CPU_DESCRIPTOR_HANDLE dsv{dsvs->GetCPUDescriptorHandleForHeapStart().ptr + 3 * dstep};
            r.device->CreateDepthStencilView(room.Get(), &dv, dsv);
            uint64_t c0 = 0, f0 = 0, x0 = 0, c1 = 0;
            mv::focus_corners_counts(c0, f0, x0);
            mv::frame_from(big, 1.0, 0);
            mv::set_focus_corners(true, 0.5f, 0, nullptr, 16);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
            r.list->Close();
            ID3D12CommandList* ls[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, ls);
            r.wait();
            mv::set_focus_corners(true, 1.0f, 0, nullptr, 16);
            mv::focus_corners_counts(c1, f0, x0);
            movedClears = c1 - c0;
            UINT w = 0, h = 0, row = 0;
            const std::vector<uint8_t> bytes = read_sub(r, room.Get(), 1, D3D12_RESOURCE_STATE_DEPTH_WRITE, w, h, row);
            moved.assign(size_t(w) * h, 0);
            for (UINT y = 0; y < h && bytes.size() >= size_t(row) * h; ++y)
                std::memcpy(&moved[size_t(y) * w], &bytes[size_t(y) * row], w * 4);
        }
    }
    const auto half = mv::focus_corner_rects(simqvfr::focus_area_from({}, 0.5), kView, kView, margin);
    std::vector<uint8_t> inHalf(inRect.size(), 0);
    for (const mv::CornerRect& q : half)
        for (uint32_t y = q.t; y < q.b; ++y)
            for (uint32_t x = q.l; x < q.r; ++x)
                inHalf[size_t(y) * kSlice + x] = inHalf[size_t(y) * kSlice + x + kView] = 1;
    int movedVsHalf = 0;  // (texels the live 50% would leave at the clear, at the near value by the frame's 100%)
    for (size_t i = 0; i < moved.size() && i < inRect.size(); ++i)
        movedVsHalf += inRect[i] && !inHalf[i] && moved[i] == 1.0f ? 1 : 0;
    const bool snapOk = movedClears == 1 && wrong(moved, 0.0f, true) == 0;
    std::printf(
        "d3d12 multiview gate focus-corners frame shape: the radius moved to 50%% after the frame, the clear by the "
        "frame's 100%%: texels off %d -> %s\n",
        wrong(moved, 0.0f, true), snapOk ? "PASS" : "CHECK");
    check(snapOk, "focus corners: a frame's clear takes the shape the frame was made with");
    std::printf(
        "d3d12 multiview gate focus-corners frame shape control: by the live 50%%, %d texel(s) at the near value "
        "would be at the clear -> %s\n",
        movedVsHalf, movedVsHalf > 0 ? "FAIL as it must" : "CHECK");
    check(movedVsHalf > 0, "focus corners: the control: the live shape would clear fewer texels");
    // The draw: focus view 0's depth (as cleared, reversed) into a depth of its own (one view's size: no room), a
    // full-screen triangle at depth 0.5 with GREATER: drawn where the depth is the clear's, not in the corners.
    int shadedMasked = -1, unshadedVisible = -1;
    {
        std::vector<uint8_t> view(size_t(kView) * kView * 4);
        for (UINT y = 0; y < kView && !rev.empty(); ++y)
            std::memcpy(&view[size_t(y) * kView * 4], &rev[size_t(y) * kSlice], kView * 4);
        ComPtr<ID3D12Resource> d = tex(r, kView, kView, DXGI_FORMAT_R32_TYPELESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_COPY_DEST);
        ComPtr<ID3D12Resource> c = tex(r, kView, kView, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        constexpr char kVs[] = R"(float4 main(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
})";
        constexpr char kPs[] = R"(float4 main() : SV_Target { return float4(1, 1, 1, 1); })";
        std::string err;
        const auto vs = dxil::compile_hlsl(kVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
        const auto ps = dxil::compile_hlsl(kPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        const auto rootBlob = serialize({0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> root;
        r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.VS = {vs.data(), vs.size()};
        pd.PS = {ps.data(), ps.size()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pso;
        if (root && !vs.empty() && !ps.empty()) r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        ComPtr<ID3D12DescriptorHeap> rtvs;
        const D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        r.device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvs));
        if (d && c && pso && rtvs && !rev.empty()) {
            write_sub(r, d.Get(), view, kView * 4, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = DXGI_FORMAT_D32_FLOAT;
            dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            const D3D12_CPU_DESCRIPTOR_HANDLE dsv{dsvs->GetCPUDescriptorHandleForHeapStart().ptr + 3 * dstep},
                rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
            r.device->CreateDepthStencilView(d.Get(), &dv, dsv);
            r.device->CreateRenderTargetView(c.Get(), nullptr, rtv);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), pso.Get());
            const float black[4] = {0, 0, 0, 0};
            r.list->ClearRenderTargetView(rtv, black, 0, nullptr);
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            const D3D12_VIEWPORT vp{0, 0, float(kView), float(kView), 0, 1};
            const D3D12_RECT sc{0, 0, LONG(kView), LONG(kView)};
            r.list->RSSetViewports(1, &vp);
            r.list->RSSetScissorRects(1, &sc);
            r.list->SetGraphicsRootSignature(root.Get());
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            r.list->Close();
            ID3D12CommandList* ls[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, ls);
            r.wait();
            UINT w = 0, h = 0, row = 0;
            const std::vector<uint8_t> px = read_sub(r, c.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, w, h, row);
            shadedMasked = unshadedVisible = 0;
            for (UINT y = 0; y < kView && px.size() >= size_t(row) * kView; ++y)
                for (UINT x = 0; x < kView; ++x) {
                    const bool lit = px[size_t(y) * row + x * 4] == 255;
                    if (inRect[size_t(y) * kSlice + x])
                        shadedMasked += lit ? 1 : 0;
                    else
                        unshadedVisible += lit ? 0 : 1;
                }
        }
    }
    const bool drawOk = shadedMasked == 0 && unshadedVisible == 0;
    std::printf(
        "d3d12 multiview gate focus-corners draw: a depth-tested draw over the masked depth, masked texels shaded %d, "
        "visible texels not shaded %d -> %s\n",
        shadedMasked, unshadedVisible, drawOk ? "PASS" : "CHECK");
    check(drawOk, "focus corners: masked texels never shaded by a depth-tested draw, every visible one is");
    // The fill on copies of the test's own (as focus AA's: unordered access, resting as a shader resource): visible
    // texels a pattern, the masked ones dark and near; filled: none dark or near, every texel within the margin (all
    // the compositor shows and the band an upscaler reads next to it) byte-identical.
    auto fillRun = [&](bool fillOn, int& darkLeft, int& nearLeft, int& visibleChanged) {
        darkLeft = nearLeft = visibleChanged = -1;
        const D3D12_RESOURCE_FLAGS u = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const auto rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ComPtr<ID3D12Resource> c = tex(r, 256, 256, DXGI_FORMAT_R16G16B16A16_FLOAT, u, D3D12_RESOURCE_STATE_COPY_DEST),
                               d = tex(r, 256, 256, DXGI_FORMAT_R32_FLOAT, u, D3D12_RESOURCE_STATE_COPY_DEST),
                               v = tex(r, 256, 256, DXGI_FORMAT_R16G16_FLOAT, u, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!c || !d || !v) return;
        const mv::CornerShape cs = mv::corner_shape(1.0f, 256, 256);
        std::vector<uint8_t> cb(256 * 256 * 8), db(256 * 256 * 4), vb(256 * 256 * 4);
        auto half = [](float f) {  // (to a half float: the pattern's values are exact)
            uint32_t b = 0;
            std::memcpy(&b, &f, 4);
            const uint32_t s = b >> 16 & 0x8000, e = (b >> 23 & 0xff), m = b & 0x7fffff;
            if (!e) return static_cast<uint16_t>(s);
            return static_cast<uint16_t>(s | (e - 112) << 10 | m >> 13);
        };
        for (uint32_t y = 0; y < 256; ++y)
            for (uint32_t x = 0; x < 256; ++x) {
                const size_t i = size_t(y) * 256 + x;
                const bool m = mv::corner_masked(cs, 256, 256, margin, x, y);
                const uint16_t px[4] = {half(m ? 0.0f : 0.25f + x / 1024.0f), half(m ? 0.0f : 0.5f),
                                        half(m ? 0.0f : 0.25f + y / 1024.0f), half(1.0f)};
                std::memcpy(&cb[i * 8], px, 8);
                const float z = m ? 1.0f : 0.25f + (x + y) / 2048.0f;
                std::memcpy(&db[i * 4], &z, 4);
                const uint16_t mv2[2] = {half(m ? 0.0f : x / 4096.0f), half(m ? 0.0f : y / 4096.0f)};
                std::memcpy(&vb[i * 4], mv2, 4);
            }
        write_sub(r, c.Get(), cb, 256 * 8, rest);
        write_sub(r, d.Get(), db, 256 * 4, rest);
        write_sub(r, v.Get(), vb, 256 * 4, rest);
        mv::focus_corners_no_fill_for_tests(!fillOn);
        mv::frame_from(big, 1.0, 0);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        mv::Geometry fg = big;
        fg.focusW = fg.focusH = 256;
        fg.eyeW = fg.eyeH = kEye;  // (the fixture's geometry carries no eye size: the frames' own do)
        fg.cornerRadius = 1.0f, fg.cornerMargin = 16;  // (the frame's shape, as frame() takes it)
        mv::focus_corners_fill_for_tests(r.list.Get(), fg, 0, c.Get(), d.Get(), v.Get(), 256, 256, rest);
        r.list->Close();
        ID3D12CommandList* ls[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, ls);
        r.wait();
        mv::focus_corners_no_fill_for_tests(false);
        UINT w = 0, h = 0, rc = 0, rd = 0, rv = 0;
        const std::vector<uint8_t> co = read_sub(r, c.Get(), 0, rest, w, h, rc),
                                   de = read_sub(r, d.Get(), 0, rest, w, h, rd),
                                   ve = read_sub(r, v.Get(), 0, rest, w, h, rv);
        if (co.size() < size_t(rc) * 256 || de.size() < size_t(rd) * 256 || ve.size() < size_t(rv) * 256) return;
        darkLeft = nearLeft = visibleChanged = 0;
        for (uint32_t y = 0; y < 256; ++y)
            for (uint32_t x = 0; x < 256; ++x) {
                const size_t i = size_t(y) * 256 + x;
                const bool m = mv::corner_masked(cs, 256, 256, margin, x, y);
                const uint8_t* cp = &co[size_t(y) * rc + x * 8];
                const uint8_t* dp = &de[size_t(y) * rd + x * 4];
                const uint8_t* vp = &ve[size_t(y) * rv + x * 4];
                if (m) {
                    uint16_t red = 0;
                    std::memcpy(&red, cp, 2);
                    float z = 0;
                    std::memcpy(&z, dp, 4);
                    darkLeft += red == 0 ? 1 : 0;
                    nearLeft += z == 1.0f ? 1 : 0;
                } else if (mv::corner_outside(cs, (x + 0.5) / 256, (y + 0.5) / 256) * 256 <= margin - 1.0) {
                    visibleChanged += std::memcmp(cp, &cb[i * 8], 8) || std::memcmp(dp, &db[i * 4], 4) ||
                                              std::memcmp(vp, &vb[i * 4], 4)
                                          ? 1
                                          : 0;
                }
            }
    };
    int dark = -1, nearN = -1, changed = -1, darkOff = -1, nearOff = -1, changedOff = -1;
    fillRun(true, dark, nearN, changed);
    const int fillErrors = errors("focus corners fill");
    fillRun(false, darkOff, nearOff, changedOff);
    errors("focus corners fill control (expected)");
    const bool fillOk = dark == 0 && nearN == 0 && changed == 0 && fillErrors == 0;
    std::printf(
        "d3d12 multiview gate focus-corners fill: masked texels dark %d, at the near depth %d; visible texels changed "
        "%d; debug errors %d -> %s\n",
        dark, nearN, changed, fillErrors, fillOk ? "PASS" : "CHECK");
    check(fillOk, "focus corners: the upscaler's inputs filled in the corners, the rest byte-identical");
    std::printf("d3d12 multiview gate focus-corners fill control: without the fill, dark %d, near %d -> %s\n", darkOff,
                nearOff, darkOff > 0 && nearOff > 0 ? "FAIL as it must" : "CHECK");
    check(darkOff > 0 && nearOff > 0,
          "focus corners: the control: without the fill dark, near texels reach the inputs");
    mv::focus_mask_for_tests(false);
    mv::focus_corners_margin_for_tests(-1);
    mv::focus_corners_filled_for_tests(false, false);
    mv::set_focus_corners(false, 0.0f, 0, nullptr, 16);
    mv::set_focus_textures(texturesBefore);
    for (int i = 0; i < 2; ++i) mv::frame_from(g, 3.0, 0);
}

}  // namespace mv12test
