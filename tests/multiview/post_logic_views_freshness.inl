// Part of post_logic_checks() (tests/multiview/post_logic.cpp), read into its body there (#include), not a file to
// compile on its own. Pure post checks: slice 1 views, the heap tail's ring, root shapes, verdicts, draw places, the
// shown source, the scene colour room, slice 1 freshness and log once.
    // Slice-1 views: a TEXTURE2D SRV keeps its mips, a TEXTURE2DMS one becomes an MS array, a buffer view refused.
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D = {1, 3, 0, 0.5f};
    const bool srvOk = mv::slice_srv(sv) && sv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                       sv.Texture2DArray.MostDetailedMip == 1 && sv.Texture2DArray.MipLevels == 3 &&
                       sv.Texture2DArray.FirstArraySlice == 1 && sv.Texture2DArray.ArraySize == 1 &&
                       sv.Texture2DArray.ResourceMinLODClamp == 0.5f;
    D3D12_SHADER_RESOURCE_VIEW_DESC ms{};
    ms.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    D3D12_SHADER_RESOURCE_VIEW_DESC buf{};
    buf.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Texture2D.MipSlice = 2;
    check(srvOk && mv::slice_srv(ms) && ms.Texture2DMSArray.FirstArraySlice == 1 && !mv::slice_srv(buf) &&
              mv::slice_uav(uv) && uv.Texture2DArray.MipSlice == 2 && uv.Texture2DArray.FirstArraySlice == 1,
          "post: slice-1 views of the game's room views (2D, 2D MS, UAV); other kinds refused");
    {  // Focus textures: which views of a room are made again over its one-mip, one-slice focus texture.
        using F = mv::CompViewFit;
        auto fit = [](const D3D12_SHADER_RESOURCE_VIEW_DESC* v, bool typeless, uint32_t mips, uint32_t samples) {
            return mv::comp_view_fit(v, typeless, mips, samples);
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC t2{}, all{}, past{}, arr{}, arr2{}, arr1{}, msv{}, cube{}, clampV{}, plane{};
        t2.ViewDimension = all.ViewDimension = past.ViewDimension = clampV.ViewDimension = plane.ViewDimension =
            D3D12_SRV_DIMENSION_TEXTURE2D;
        t2.Texture2D = {0, 1, 0, 0.0f};
        all.Texture2D = {0, UINT(-1), 0, 0.0f};
        past.Texture2D = {1, 1, 0, 0.0f};
        clampV.Texture2D = {0, 1, 0, 0.5f};
        plane.Texture2D = {0, 1, 1, 0.0f};
        arr.ViewDimension = arr2.ViewDimension = arr1.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        arr.Texture2DArray = {0, 1, 0, 1, 0, 0.0f};
        arr2.Texture2DArray = {0, 1, 0, 2, 0, 0.0f};
        arr1.Texture2DArray = {0, 1, 1, 1, 0, 0.0f};
        msv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        cube.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        const mv::CompView a1 = fit(&t2, false, 1, 1), a2 = fit(&all, false, 1, 1), a3 = fit(&msv, false, 1, 1),
                           a4 = fit(nullptr, false, 1, 1), a5 = fit(&all, false, 4, 1), a6 = fit(nullptr, false, 3, 1),
                           a7 = fit(&t2, false, 4, 1), a8 = fit(&plane, false, 1, 1);
        const mv::CompView r1 = fit(&past, false, 4, 1), r2 = fit(&arr, false, 1, 1), r3 = fit(&arr1, false, 1, 1),
                           r4 = fit(&msv, false, 1, 4), r5 = fit(&cube, false, 1, 1), r6 = fit(nullptr, true, 1, 1),
                           r7 = fit(&clampV, false, 1, 1), r8 = fit(&msv, false, 2, 1);
        const bool accepted = a1.fit == F::kTop && !a1.ms && a2.fit == F::kTop && a3.fit == F::kTop && a3.ms &&
                              a4.fit == F::kTop && a5.fit == F::kTopIfMip0 && a6.fit == F::kTopIfMip0 &&
                              a7.fit == F::kTop && a8.fit == F::kTop && a8.plane == 1;
        int refusedN = 0;
        for (const mv::CompView& x : {r1, r2, r3, r4, r5, r6, r7, r8})
            refusedN += x.fit == F::kRefused && x.why ? 1 : 0;
        std::printf(
            "d3d12 multiview gate focus-textures view forms: accepted 2D top=%d all-mips-of-one=%d MS of one "
            "sample=%d default=%d plane 1=%d; top-if-mip-0 all-of-four=%d default-of-three=%d; refused %d of 8 (first "
            "mip 1: %s; array: %s; MS room: %s) -> %s\n",
            a1.fit == F::kTop, a2.fit == F::kTop, a3.fit == F::kTop && a3.ms, a4.fit == F::kTop,
            a8.fit == F::kTop && a8.plane == 1, a5.fit == F::kTopIfMip0, a6.fit == F::kTopIfMip0, refusedN,
            r1.why ? r1.why : "-", r2.why ? r2.why : "-", r4.why ? r4.why : "-",
            accepted && refusedN == 8 ? "PASS" : "CHECK (see the numbers)");
        check(accepted && refusedN == 8,
              "focus textures: a room's 2D view of its top mip (or MS view of its one sample) is remade over its "
              "focus texture, a "
              "view of lower mips only on mip-0 reads, any other view refused with why");
    }
    // The heap tail's ring: slots taken while their list isn't submitted, stamped at the submission, free once that
    // queue's fence passed them; a list reset unsubmitted gives them back.
    mv::DescriptorRing ring;
    ring.reset(100);
    uint64_t done[mv::DescriptorRing::kQueues] = {};
    uint32_t at = 0, at2 = 0, at3 = 0;
    bool r1 = ring.alloc(60, done, at) && at == 0 && !ring.alloc(60, done, at2) && ring.alloc(40, done, at2) &&
              at2 == 60 && ring.busy(done) == 100;
    ring.submit(0, 60, mv::DescriptorRing::stamp_of(0, 5));
    ring.submit(60, 40, mv::DescriptorRing::stamp_of(1, 3));
    const bool inFlight = !ring.alloc(10, done, at3);
    done[0] = 4;
    const bool notYet = !ring.alloc(10, done, at3);
    done[0] = 5;
    r1 = r1 && inFlight && notYet && ring.alloc(10, done, at3) && at3 == 0 && ring.busy(done) == 50;
    uint32_t at4 = 0;
    const bool pendingHeld = ring.alloc(10, done, at4) && at4 == 10;  // (never submitted: given back at its reset)
    ring.release(at4, 10);
    uint32_t at5 = 0;
    done[1] = 3;
    r1 = r1 && pendingHeld && ring.alloc(50, done, at5) && at5 == 20 && !ring.alloc(101, done, at);
    check(r1, "post: the heap tail's ring frees slots as our fence on their queue passes them, never while in flight");
    // Root shapes: a table's UAVs and unbounded UAV range, a heap the shaders index; a draw that may write a UAV.
    D3D12_DESCRIPTOR_RANGE1 rng[3] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 3},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT_MAX, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
    D3D12_ROOT_PARAMETER1 rps[3] = {};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[0].DescriptorTable = {1, rng};  // 3 SRVs
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[1].DescriptorTable = {2, rng};  // 3 SRVs and a UAV
    rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[2].DescriptorTable = {1, rng + 2};  // unbounded UAVs
    D3D12_ROOT_SIGNATURE_DESC1 rsd{3, rps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const mv::RootShape rs = mv::root_shape(rsd);
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    const mv::RootShape direct = mv::root_shape(rsd);
    uint64_t bound[64] = {};
    bound[0] = 1;
    const bool srvOnly = !mv::draw_may_write_uav(rs, bound, 0);
    bound[1] = 1;
    const bool withUav = mv::draw_may_write_uav(rs, bound, 0);
    bound[1] = 0;
    bound[2] = 1;
    const bool unboundedUav = mv::draw_may_write_uav(rs, bound, 0);
    bound[2] = 0;
    const bool shapes = rs.params[1].used == 0xf && rs.params[1].uav == 0x8 && rs.params[2].unboundedUav &&
                        !rs.params[0].unboundedUav && !rs.directHeap && direct.directHeap;
    check(shapes && srvOnly && withUav && unboundedUav && mv::draw_may_write_uav(rs, bound, 1) &&
              mv::draw_may_write_uav(direct, bound, 0),
          "root shapes: UAV ranges and the heap indexed by the shaders read; a draw binding any may write a UAV");
    // Verdicts: a post (room in, room out), a histogram (other UAV), a scene draw (room depth), no room read.
    mv::PassTally t;
    t.roomSrv = 3;
    t.roomTarget = true;
    const bool d1 = mv::post_verdict(t, false) == mv::PostVerdict::kDouble;
    mv::PassTally h;
    h.roomSrv = 1;
    h.otherUav = 2;
    h.roomUav = 1;
    mv::PassTally sc = t;
    sc.roomDepth = true;
    mv::PassTally none;
    none.roomTarget = true;
    mv::PassTally rw;
    rw.roomUav = 2;
    mv::PassTally lib = t;
    lib.noTail = 1;  // (a library's own heap, NGX's: its dispatches can't be remade)
    mv::PassTally bindless = t;
    bindless.unboundedUav = 1;
    mv::PassTally indexed = t;
    indexed.directHeap = true;
    mv::PassTally hand = none;
    hand.hands = 1;  // (stage 3: the game's upscaler output read as our focus view)
    check(d1 && mv::post_verdict(h, true) == mv::PostVerdict::kOtherOutput &&
              mv::post_verdict(sc, false) == mv::PostVerdict::kDepthBound &&
              mv::post_verdict(none, false) == mv::PostVerdict::kNoRoomRead &&
              mv::post_verdict(rw, true) == mv::PostVerdict::kDouble &&
              mv::post_verdict(lib, false) == mv::PostVerdict::kNoTail &&
              mv::post_verdict(bindless, false) == mv::PostVerdict::kUnboundedUav &&
              mv::post_verdict(indexed, true) == mv::PostVerdict::kDirectHeap &&
              mv::post_verdict(hand, false) == mv::PostVerdict::kDouble,
          "post: verdicts (a post doubled; a histogram, a scene draw, a pass reading no room, an unbounded UAV range, "
          "a heap the shaders index kept single; a hand-back read doubled)");
    check(mv::per_eye_may_take(mv::PostVerdict::kDepthBound) && mv::per_eye_may_take(mv::PostVerdict::kNoRoomRead) &&
              !mv::per_eye_may_take(mv::PostVerdict::kUnrecorded) && !mv::per_eye_may_take(mv::PostVerdict::kRootUav),
          "post: a full-screen draw stage 1 refused goes on to stage 2 only as a scene draw");
    check(
        mv::display_referred(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) && mv::display_referred(DXGI_FORMAT_R10G10B10A2_UNORM) &&
            !mv::display_referred(DXGI_FORMAT_R11G11B10_FLOAT) && !mv::display_referred(DXGI_FORMAT_R16G16B16A16_FLOAT),
        "post: the focus image's source is a display format, never an HDR intermediate");
    // A full-screen draw's place: the whole atlas scissored to both focus views; the right eye's moved over its own.
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.focusW = 1400;
    g.focusH = 1100;
    D3D12_VIEWPORT vo{};
    D3D12_RECT so{};
    const bool whole = mv::post_draw_area(g, {0, 0, 4152, 1667, 0, 1}, vo, so) && so.right == 2800 && so.bottom == 1100;
    const bool right = mv::post_draw_area(g, {2076, 0, 2076, 1667, 0, 1}, vo, so) && vo.TopLeftX == 1400 &&
                       so.left == 1400 && so.right == 2800;
    const bool part = !mv::post_draw_area(g, {0, 0, 1038, 834, 0, 1}, vo, so);
    check(whole && right && part, "post: a full-screen draw's area (the atlas, one eye moved over its focus view)");
    // The veil's map is remap_rows' pixel map: a focus view's centre reads its box centre.
    g.box = 0.25;
    g.centre[0][0] = 0.1f;
    g.centre[1][1] = -0.2f;
    double eu = 0, ev = 0;
    const bool inLeft = mv::veil_eye_uv(g, (700.0) / 4152, 550.0 / 1667, eu, ev);
    const bool centreOk =
        inLeft && close_to(eu * 4152, 2076 * (1 + 0.1) / 2, 0.5) && close_to(ev * 1667, 1667 / 2.0, 0.5);
    const bool outside = !mv::veil_eye_uv(g, 3000.0 / 4152, 0.5, eu, ev) && close_to(eu, 3000.0 / 4152, 1e-12);
    check(centreOk && outside, "post: the veil's map sends a focus view's centre to its box centre, outside unchanged");

    // The final pass's viewport, traced from the submitted image to the atlas the room is laid out in: rooms of
    // 4152x1667 with a submitted image of 2076x833 (views side by side), per-eye images, the atlas size itself.
    {
        mv::Geometry fg;
        fg.eyeW = 2076;
        fg.eyeH = 1667;
        mv::SubmittedLayout pair;
        pair.on[0] = pair.on[1] = true;
        pair.x[1] = pair.w[0] = pair.w[1] = 1038;
        pair.h[0] = pair.h[1] = 833;
        D3D12_VIEWPORT out{};
        const bool wholeOk = !mv::final_viewport(fg, pair, {0, 0, 2076, 833, 0, 1}, 2076, 833, out) &&
                             out.Width == 4152 && out.Height == 1667 && out.TopLeftX == 0;
        const bool rightOk = !mv::final_viewport(fg, pair, {1038, 0, 1038, 833, 0, 1}, 2076, 833, out) &&
                             out.TopLeftX == 2076 && out.Width == 2076;
        mv::SubmittedLayout one;  // (a chain per eye: view 1's alone on this image)
        one.on[1] = true;
        one.w[1] = 1038;
        one.h[1] = 833;
        const bool perEye = !mv::final_viewport(fg, one, {0, 0, 1038, 833, 0, 1}, 1038, 833, out) &&
                            out.TopLeftX == 2076 && out.Width == 2076 && out.Height == 1667;
        const bool notSubmitted = mv::final_viewport(fg, {}, {0, 0, 2076, 833, 0, 1}, 2076, 833, out) != nullptr;
        const char* partWhy = mv::final_viewport(fg, pair, {0, 0, 2076, 400, 0, 1}, 2076, 833, out);
        DXGI_FORMAT ours{}, copy{};
        mv::final_formats(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, ours, copy);
        const bool srgb = ours == DXGI_FORMAT_R8G8B8A8_TYPELESS && copy == DXGI_FORMAT_R8G8B8A8_UNORM;
        mv::final_formats(DXGI_FORMAT_R10G10B10A2_UNORM, ours, copy);
        const bool ten = ours == DXGI_FORMAT_R10G10B10A2_TYPELESS && copy == DXGI_FORMAT_R10G10B10A2_UNORM;
        const bool msaa = mv::final_target_why(4, DXGI_FORMAT_R8G8B8A8_UNORM) != nullptr;
        // The focus image's copy group and UAV member of the submitted image's format (a BGRA sRGB chain: BGRA
        // typeless, written through BGRA UNORM); a depth chain's format is no group of ours.
        DXGI_FORMAT image{}, write{};
        const bool bgra = mv::focus_image_formats(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, image, write) &&
                          image == DXGI_FORMAT_B8G8R8A8_TYPELESS && write == DXGI_FORMAT_B8G8R8A8_UNORM;
        const bool depthNot =
            !mv::focus_image_formats(DXGI_FORMAT_D32_FLOAT, image, write) && image == DXGI_FORMAT_R8G8B8A8_UNORM;
        const bool ok =
            wholeOk && rightOk && perEye && notSubmitted && partWhy && srgb && ten && msaa && bgra && depthNot;
        std::printf(
            "d3d12 multiview gate F1b final logic: whole=%d right=%d per_eye=%d not_submitted=%d srgb=%d ten_bit=%d "
            "msaa_refused=%d image_bgra=%d image_depth_not=%d -> %s\n",
            wholeOk, rightOk, perEye, notSubmitted, srgb, ten, msaa, bgra, depthNot, ok ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b final logic control: a viewport over part of the image (%s) -> %s\n",
                    partWhy ? partWhy : "taken", partWhy ? "FAIL as it must" : "CHECK (taken)");
        check(ok, "post: the final pass's viewport traced from the submitted image to the atlas; its formats");
    }
    // The shown source's hysteresis (SourceGate, 90 fps frames, hold 2 s): a final pass steady for 2 s is shown; a
    // 1-frame gap (and a 2-frame one, within the grace) never changes it; a phase that comes and goes for under 2 s
    // never flips it; 2 s without a final pass shows the periphery alone (kNone), never the debug source; back after 2 s
    // steady. Control: hold 0 follows every frame (a 1-frame gap goes to none at once).
    {
        const uint64_t hold = 2000;
        auto atMs = [](int frame) { return static_cast<uint64_t>(frame) * 1000 / 90; };
        auto run = [&](mv::SourceGate& sg, uint32_t& since, int from, int to, bool final, uint64_t holdMs,
                       int& changes) {
            for (int f = from; f < to; ++f) {
                since = final ? 0 : since + 1;
                changes += mv::source_step(sg, mv::source_candidate(since, false, false), atMs(f), holdMs) ? 1 : 0;
            }
        };
        mv::SourceGate sg;
        uint32_t since = 1000;
        int changes = 0;
        run(sg, since, 0, 170, true, hold, changes);  // (1.9 s: not yet)
        const bool notYetShown = sg.shown == mv::FocusFrom::kNone;
        run(sg, since, 170, 200, true, hold, changes);
        const bool shown = sg.shown == mv::FocusFrom::kFinalPass && changes == 1;
        run(sg, since, 200, 203, false, hold, changes);  // (3 frames without: past the 2-frame grace)
        run(sg, since, 203, 300, true, hold, changes);
        const bool gapKept = sg.shown == mv::FocusFrom::kFinalPass && changes == 1;
        for (int f = 300; f < 700; f += 60) {  // (on 0.33 s, off 0.33 s: comes and goes)
            run(sg, since, f, f + 30, false, hold, changes);
            run(sg, since, f + 30, f + 60, true, hold, changes);
        }
        const bool flickerKept = sg.shown == mv::FocusFrom::kFinalPass && changes == 1;
        run(sg, since, 700, 900, false, hold, changes);  // (2 s without, past the grace)
        const bool gone = sg.shown == mv::FocusFrom::kNone && changes == 2;
        const bool neverDebug = sg.shown != mv::FocusFrom::kDebugFallback;
        run(sg, since, 900, 1100, true, hold, changes);
        const bool back = sg.shown == mv::FocusFrom::kFinalPass && changes == 3;
        // A held frame (the check's verdict, a passing hold) is a candidate of none; the post chain's room output only
        // without a final pass.
        const bool heldNone = mv::source_candidate(0, true, true) == mv::FocusFrom::kNone &&
                              mv::source_candidate(5, true, false) == mv::FocusFrom::kRoomOutput &&
                              mv::source_candidate(1, true, false) == mv::FocusFrom::kFinalPass;
        mv::SourceGate c;
        uint32_t cs = 1000;
        int cChanges = 0;
        run(c, cs, 0, 10, true, 0, cChanges);
        run(c, cs, 10, 13, false, 0, cChanges);
        const bool ctlFlips = c.shown == mv::FocusFrom::kNone;
        const bool ok = notYetShown && shown && gapKept && flickerKept && gone && neverDebug && back && heldNone;
        std::printf(
            "d3d12 multiview gate F1b source hysteresis: not_yet=%d shown=%d gap_kept=%d flicker_kept=%d "
            "gone_after_2s=%d never_debug=%d back=%d held_none=%d changes=%d -> %s\n",
            notYetShown, shown, gapKept, flickerKept, gone, neverDebug, back, heldNone, changes,
            ok ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b source hysteresis control: hold 0, a 3-frame gap, shown=%d -> %s\n",
                    static_cast<int>(c.shown), ctlFlips ? "FAIL as it must" : "CHECK (kept)");
        check(ok && ctlFlips,
              "source: shown after 2 s steady, kept through gaps and flicker under 2 s, the periphery alone after 2 s "
              "without, never the debug source");
    }
    // The scene colour room by D3D12 facts (pick_scene, PassGraph::ancestor): the stereo passes' colour target the
    // final pass's input descends from, whatever its format, size or the pass order; without a path, the most
    // colour-like format class then the most drawn; never a non-colour target (depth, flags). Control: no candidate.
    {
        static const int scene16 = 0, scene11 = 0, other11 = 0, flags = 0, mid = 0, ngx = 0, input = 0, depthT = 0;
        auto cands = [&](DXGI_FORMAT a, DXGI_FORMAT b) {
            return std::vector<mv::SceneCandidate>{{&scene16, a, 10},
                                                   {&other11, b, 50},
                                                   {&flags, DXGI_FORMAT_R8_UINT, 500},
                                                   {&depthT, DXGI_FORMAT_R32_FLOAT, 900}};
        };
        bool allOk = true;
        int tried = 0;
        // (pass orders: the chain written in either order, an edge from last frame; formats: the scene in RGBA16F or
        // R11G11B10 with a more colour-like decoy drawn more)
        const DXGI_FORMAT formats[2][2] = {{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT},
                                           {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT}};
        for (int order = 0; order < 3; ++order)
            for (const auto& f : formats) {
                mv::PassGraph graph;
                if (order == 0) {  // scene -> mid (a pass) -> ngx (an unseen writer) -> input
                    graph.wrote(&mid, &scene16);
                    graph.wrote(&ngx, &mid);
                    graph.wrote(&input, &ngx);
                } else if (order == 1) {  // the same edges recorded backwards, flags read on the way
                    graph.wrote(&input, &ngx);
                    graph.wrote(&ngx, &mid);
                    graph.wrote(&ngx, &flags);
                    graph.wrote(&mid, &scene16);
                } else {  // the first edges last frame's
                    graph.wrote(&mid, &scene16);
                    graph.next_frame();
                    graph.wrote(&ngx, &mid);
                    graph.wrote(&input, &ngx);
                }
                const auto c = cands(f[0], f[1]);
                std::vector<const void*> path;
                const void* anc = graph.ancestor(
                    &input,
                    [&](const void* x) {
                        return std::any_of(c.begin(), c.end(), [&](const mv::SceneCandidate& k) {
                            return k.room == x && mv::colour_rank(k.format) > 0;
                        });
                    },
                    &path);
                int how = -1;
                const void* pick = mv::pick_scene(c, anc, how);
                const bool ok = pick == &scene16 && how == 1 && path.size() == 4 && path.front() == &input &&
                                path.back() == &scene16;
                allOk = allOk && ok;
                ++tried;
            }
        // No path: the most colour-like class first (R11G11B10 over RGBA16F), then the most drawn; never flags/depth.
        int how = -1;
        const auto c = cands(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT);
        const bool fallback = mv::pick_scene(c, nullptr, how) == &other11 && how == 2;
        const auto same = std::vector<mv::SceneCandidate>{{&scene16, DXGI_FORMAT_R16G16B16A16_FLOAT, 10},
                                                          {&scene11, DXGI_FORMAT_R16G16B16A16_FLOAT, 40}};
        const bool mostDrawn = mv::pick_scene(same, nullptr, how) == &scene11 && how == 2;
        const bool notFlags = mv::pick_scene(c, &flags, how) == &other11 && how == 2;  // (a non-colour ancestor)
        const auto noColour = std::vector<mv::SceneCandidate>{{&flags, DXGI_FORMAT_R8_UINT, 5}};
        const bool ctlNone = mv::pick_scene(noColour, nullptr, how) == nullptr && how == 0;
        const bool ok = allOk && fallback && mostDrawn && notFlags;
        std::printf(
            "d3d12 multiview gate F1b scene colour: lineage=%d of %d (orders x formats) fallback_class=%d "
            "most_drawn=%d not_flags=%d -> %s\n",
            allOk ? tried : 0, tried, fallback, mostDrawn, notFlags, ok ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b scene colour control: only a flags target drawn, picked=%d -> %s\n",
                    ctlNone ? 0 : 1, ctlNone ? "FAIL as it must" : "CHECK (picked one)");
        check(ok && ctlNone,
              "scene colour: the stereo colour target the final pass's input descends from (any format, pass order, "
              "an edge from last frame); else the most colour-like most drawn; never flags or depth");
    }
    // Slice 1's freshness by D3D12 semantics: a write window (a write state entered and left) with work whose writes
    // aren't enumerated is an unseen writer's slice-0 write, its input the room made readable as it opened; a plain
    // round trip is no write (the control). A stale slice 1 is filled by copy (same samples) or resolve (multisampled
    // source), never across formats that don't copy.
    {
        const D3D12_RESOURCE_STATES rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        static const int input = 0;
        mv::SliceWrites w;
        mv::slice_written(w, 1, true);
        mv::slice_transition(w, 2, srv, uav, 5, &input, 1);
        const bool unseen = mv::slice_transition(w, 3, uav, srv, 6) && mv::slice1_stale(w) && w.from == &input &&
                            w.why == mv::kUnseenWriter;
        mv::SliceWrites trip;
        mv::slice_written(trip, 1, true);
        mv::slice_transition(trip, 2, srv, rt, 7);
        const bool roundTrip = !mv::slice_transition(trip, 3, rt, srv, 7) && !mv::slice1_stale(trip);
        mv::SliceWrites seen;  // (a seen write in the window closes it: no unseen writer after it)
        mv::slice_transition(seen, 1, srv, uav, 8);
        mv::slice_written(seen, 2, true);
        const bool seenClosed = !mv::slice_transition(seen, 3, uav, srv, 9) && !mv::slice1_stale(seen);
        mv::SliceWrites single;
        mv::slice_written(single, 4, false, &input, "kept single");
        const bool singleStale = mv::slice1_stale(single);
        const bool fills =
            mv::slice_fill(1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, DXGI_FORMAT_R16G16B16A16_TYPELESS) ==
                mv::SliceFill::kCopy &&
            mv::slice_fill(4, DXGI_FORMAT_R11G11B10_FLOAT, 1, DXGI_FORMAT_R11G11B10_FLOAT) == mv::SliceFill::kResolve &&
            mv::slice_fill(1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, DXGI_FORMAT_R11G11B10_FLOAT) == mv::SliceFill::kNone &&
            mv::slice_fill(1, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, DXGI_FORMAT_R16G16B16A16_FLOAT) ==
                mv::SliceFill::kNone;
        const bool ok = unseen && roundTrip && seenClosed && singleStale && fills;
        std::printf(
            "d3d12 multiview gate F1b freshness logic: unseen=%d round_trip_clean=%d seen_closes=%d single_stale=%d "
            "fills=%d -> %s\n",
            unseen, roundTrip, seenClosed, singleStale, fills, ok ? "PASS" : "CHECK (see above)");
        mv::SliceWrites ctl;  // the control: the same window without unseen work counted as a write
        mv::slice_written(ctl, 1, true);
        mv::slice_transition(ctl, 2, srv, uav, 5);
        const bool ctlStale = mv::slice_transition(ctl, 3, uav, srv, 5);
        std::printf(
            "d3d12 multiview gate F1b freshness logic control: a round trip with no unseen work, stale=%d -> %s\n",
            ctlStale, ctlStale ? "CHECK (a round trip read as a write)" : "FAIL as it must");
        check(ok && !ctlStale,
              "freshness: an unseen writer told from a state round trip; kept-single writes leave slice 1 stale; fills "
              "by copy or resolve only");
    }
    // The fill's walk up a lineage: C (stale) <- B (stale) <- A (fresh): filled from A, two steps up; a step of another
    // format stops it (other content), a cycle stops it. The control: the same walk with A stale too finds nothing.
    {
        static const int na = 0, nb = 0, nc = 0, nx = 0;
        struct N {
            const void* id;
            mv::FillNode n;
        };
        std::vector<N> nodes;
        auto node = [&](const void* id, uint64_t s0, uint64_t s1, const void* from, DXGI_FORMAT f) {
            mv::FillNode n;
            n.w.slice0 = s0;
            n.w.slice1 = s1;
            n.w.from = from;
            n.samples = 1;
            n.format = f;
            nodes.push_back({id, n});
        };
        auto lookup = [&](const void* id, mv::FillNode& out) {
            for (const N& k : nodes)
                if (k.id == id) return out = k.n, true;
            return false;
        };
        const DXGI_FORMAT hdr = DXGI_FORMAT_R11G11B10_FLOAT;
        node(&na, 1, 1, nullptr, hdr);
        node(&nb, 3, 2, &na, hdr);
        const void* path[mv::kFillHops];
        uint32_t hops = 0;
        const char* why = nullptr;
        const bool twoUp = mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why) == &na && hops == 2;
        nodes.clear();
        node(&na, 1, 1, nullptr, hdr);
        node(&nb, 3, 2, &na, DXGI_FORMAT_R16G16B16A16_FLOAT);
        const bool otherFormat = !mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why);
        nodes.clear();
        node(&nb, 3, 2, &nx, hdr);
        node(&nx, 3, 2, &nb, hdr);
        const bool cycle = !mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why);
        nodes.clear();
        node(&na, 2, 1, nullptr, hdr);
        node(&nb, 3, 2, &na, hdr);
        const bool ctlFound = mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why) != nullptr;
        // The pass graph: a stale read by a pass whose output reaches the final pass holds (its path named); one whose
        // output the final pass never reads doesn't; with no final pass seen, every stale read holds (as before).
        mv::PassGraph pg;
        pg.wrote(mv::final_root(), &nc);  // the final pass reads C
        pg.wrote(&nc, &nb);               // C written from B (e.g. NGX's)
        pg.wrote(&nx, &na);               // X written from A: nothing reads X
        mv::PassGraph::Stale onPath, offPath;
        onPath.room = &na;  // (a pass that wrote B from a stale A)
        onPath.outs[0] = &nb;
        onPath.nOuts = 1;
        offPath.room = &na;
        offPath.outs[0] = &nx;
        offPath.nOuts = 1;
        std::vector<const void*> p;
        const bool feeds = pg.feeds(onPath, p) && p.size() == 4 && p[0] == mv::final_root() && p[1] == &nc &&
                           p[2] == &nb && p[3] == &na;
        const bool notFeeds = !pg.feeds(offPath, p);
        pg.next_frame();  // (last frame's edges still count)
        const bool lastFrame = pg.rooted() && pg.feeds(onPath, p);
        pg.next_frame();
        const bool unrooted = !pg.rooted();
        const bool ok = twoUp && otherFormat && cycle && feeds && notFeeds && lastFrame && unrooted;
        std::printf(
            "d3d12 multiview gate F1b fill walk and pass graph logic: two_up=%d other_format_stops=%d cycle_stops=%d "
            "on_path=%d off_path_free=%d last_frame=%d unrooted=%d -> %s\n",
            twoUp, otherFormat, cycle, feeds, notFeeds, lastFrame, unrooted, ok ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate F1b fill walk and pass graph logic control: every ancestor stale, found=%d -> %s\n",
            ctlFound, ctlFound ? "CHECK (a stale ancestor used)" : "FAIL as it must");
        check(
            ok && !ctlFound,
            "fill walk: the nearest fresh ancestor of one format, past stale ones; pass graph: a stale read holds only "
            "on the final pass's path");
    }
    // The check's verdict: three checks in a row with the focus's luma off the eye's by more than 10% hold the focus
    // image (a milky or dark focus); two don't; one in range clears it.
    {
        uint32_t bad = 0;
        double ratio = 0;
        const bool two = !mv::check_ratio(0.30, 0.50, ratio, bad, 3) && !mv::check_ratio(0.30, 0.50, ratio, bad, 3);
        const bool third = mv::check_ratio(0.30, 0.50, ratio, bad, 3);
        const bool clears = !mv::check_ratio(0.49, 0.50, ratio, bad, 3) && bad == 0;
        const bool darkOk = !mv::check_ratio(0.001, 0.01, ratio, bad, 1);
        std::printf("d3d12 multiview gate F1b check logic: two_kept=%d clears=%d dark_no_verdict=%d -> %s\n", two,
                    clears, darkOk, two && clears && darkOk ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate F1b check logic control: a focus at 0.6 of the eye three times, held=%d -> %s\n",
            third, third ? "FAIL as it must" : "CHECK (not held)");
        check(two && third && clears && darkOk, "check: the focus held after 3 mismatched checks in a row, not before");
        // A dim scene (night): 0.030 against 0.036 is a ratio of 0.83 but within the floor: never held. The race's
        // tonemap-less focus (0.215 against 0.286) still is. Control: the ratio alone holds the dim one.
        uint32_t dimBad = 0, raceBad = 0, ratioOnlyBad = 0;
        bool dimHeld = false, raceHeld = false;
        for (int i = 0; i < 3; ++i) {
            dimHeld = mv::check_ratio(0.030, 0.036, ratio, dimBad, 3) || dimHeld;
            raceHeld = mv::check_ratio(0.215, 0.286, ratio, raceBad, 3);
            const double r0 = 0.030 / 0.036;
            ratioOnlyBad = r0 >= 0.9 && r0 <= 1.1 ? 0 : ratioOnlyBad + 1;
        }
        const bool floorOk = !dimHeld && dimBad == 0 && raceHeld;
        std::printf("d3d12 multiview gate F1b check floor: dim_held=%d race_held=%d -> %s\n", dimHeld, raceHeld,
                    floorOk ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b check floor control: the ratio alone, a dim 0.83 held=%d -> %s\n",
                    ratioOnlyBad >= 3, ratioOnlyBad >= 3 ? "FAIL as it must" : "CHECK (not held)");
        check(floorOk && ratioOnlyBad >= 3,
              "check: a dim scene within the absolute floor of the eye is never held; a darker focus image still is");
    }
    // Log once: a swap chain's three images in turn (30 frames) named 3 times; a mask index naming two textures in turn,
    // twice. Control: the last one only remembered (the old lines): every frame.
    {
        mv::SeenOnce<const void*, 8> images;
        mv::SeenOnce<uint64_t, 256> verdicts;
        int imageLines = 0, verdictLines = 0, oldImageLines = 0, oldVerdictLines = 0;
        int img[3] = {};
        const void* last = nullptr;
        int lastVerdict = -1;
        for (int f = 0; f < 30; ++f) {
            const void* x = &img[f % 3];
            imageLines += images.first(x) ? 1 : 0;
            oldImageLines += x != last ? 1 : 0;
            last = x;
            const int v = f % 2;  // (not a room / not produced, in turn)
            verdictLines += v != lastVerdict && verdicts.first(uint64_t(v) << 48 | uint64_t(v + 1)) ? 1 : 0;
            oldVerdictLines += v != lastVerdict ? 1 : 0;
            lastVerdict = v;
        }
        const bool onceOk = imageLines == 3 && verdictLines == 2;
        std::printf("d3d12 multiview gate log once: image lines %d of 30 frames, mask verdict lines %d -> %s\n",
                    imageLines, verdictLines, onceOk ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate log once control: the last one remembered, %d and %d lines -> %s\n",
                    oldImageLines, oldVerdictLines,
                    oldImageLines == 30 && oldVerdictLines == 30 ? "FAIL as it must" : "CHECK");
        check(onceOk && oldImageLines == 30 && oldVerdictLines == 30,
              "log once: values that come back in turn are named once, not every frame");
    }
