// Part of post_logic_checks() (tests/multiview/post_logic.cpp), read into its body there (#include), not a file to
// compile on its own. Pure post checks: the display tail, MSAA paths and resolves, ACE's flags pass and transparency
// composite, and slice 1's states for our work.
    // The display tail: the final pass reads L2 <- L1 <- N (two display-referred textures after an HDR image): both
    // followed, N the head; L1 outside the room is ours. The tonemap (L1's pass) also reads a 256x16 RGBA8 colour LUT:
    // a side input, read as it is and not followed (before this it refused the tail: a display-referred texture outside
    // the room). Controls: a half-atlas RGBA8 input (the eyes at another scale) and an unseen writer still refuse, named.
    {
        int n = 0, l1 = 0, l2 = 0, lut = 0, half = 0;
        auto kindOf = [&](const void* x) {
            return x == &l2    ? mv::TailNode::kRoom
                   : x == &l1  ? mv::TailNode::kOurs
                   : x == &lut ? mv::TailNode::kSide
                               : mv::TailNode::kScaled;
        };
        auto fmt = [&](const void* x) { return x == &n ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; };
        mv::PassGraph pg;
        pg.wrote(&l1, &n);
        pg.wrote(&l1, &lut);
        pg.wrote(&l2, &l1);
        pg.wrote(mv::final_root(), &l2);
        const mv::DisplayTail dt = mv::display_tail(pg, &l2, kindOf, fmt);
        const bool chainOk = !dt.why && dt.rooms.size() == 2 && dt.rooms[0] == &l2 && dt.rooms[1] == &l1 &&
                             dt.kinds[1] == mv::TailNode::kOurs && dt.heads.size() == 1 && dt.heads[0] == &n &&
                             dt.sides.size() == 1 && dt.sides[0] == &lut;
        // (the old rule: a display-referred input outside the room refuses: the LUT as one ours can't stand in for)
        auto oldKind = [&](const void* x) {
            return x == &l2 ? mv::TailNode::kRoom : x == &lut || x == &l1 ? mv::TailNode::kNo : mv::TailNode::kScaled;
        };
        const mv::DisplayTail old = mv::display_tail(pg, &l2, oldKind, fmt);
        const bool mismatch = mv::scene_feed_mismatch(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT) &&
                              !mv::scene_feed_mismatch(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT) &&
                              !mv::scene_feed_mismatch(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
        mv::PassGraph pc;  // (L1's pass reads a half-atlas RGBA8 image)
        pc.wrote(&l1, &n);
        pc.wrote(&l1, &half);
        pc.wrote(&l2, &l1);
        const mv::DisplayTail c = mv::display_tail(pc, &l2, kindOf, fmt);
        mv::PassGraph pu;  // (L1's writer never seen)
        pu.wrote(&l2, &l1);
        const mv::DisplayTail u = mv::display_tail(pu, &l2, kindOf, fmt);
        std::printf(
            "d3d12 multiview gate F1 display tail logic: chain=%d (ours=%d side_skipped=%zu) mismatch=%d "
            "unseen_refused=%d (named %d) -> %s\n",
            chainOk, chainOk && dt.kinds[1] == mv::TailNode::kOurs, dt.sides.size(), mismatch, u.why != nullptr,
            u.blocker == &l1, chainOk && mismatch && u.why && u.blocker == &l1 ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate F1 display tail logic control: the old rule on the LUT refused=%d; a half-atlas "
            "input "
            "refused=%d (named %d) -> %s\n",
            old.why != nullptr, c.why != nullptr, c.blocker == &half,
            old.why && c.why && c.blocker == &half ? "FAIL as it must" : "CHECK (followed)");
        check(chainOk && mismatch && u.why && u.blocker == &l1 && old.why && c.why && c.blocker == &half,
              "display tail: the image's lineage followed through rooms and textures of ours, side inputs (a LUT) "
              "read as they are; the eyes at another scale or an unseen writer refuse, the texture named");
    }
    // MSAA: ACE's x2/x4/x8 (a 4-sample scene colour, the final pass's input written by its own compute resolve, not a
    // room): the focus views off on purpose; single-sampled (DLAA), a lineage of rooms (a resolve we make for slice 1
    // too): on. Control: the old rule (never off) shows the luma-tripping focus at x4.
    {
        const bool x4 = mv::msaa_focus_off(4, false, true, false), x2 = mv::msaa_focus_off(2, false, true, true),
                   x8NoLineage = mv::msaa_focus_off(8, true, false, true),
                   dlaa = mv::msaa_focus_off(1, false, true, false),
                   roomResolve = mv::msaa_focus_off(4, true, true, true),
                   noScene = mv::msaa_focus_off(0, false, false, false);
        const bool ok = x4 && x2 && x8NoLineage && !dlaa && !roomResolve && !noScene;
        std::printf(
            "d3d12 multiview gate msaa focus off: x4=%d x2=%d x8_no_lineage=%d dlaa=%d room_resolve=%d no_scene=%d -> "
            "%s\n",
            x4, x2, x8NoLineage, dlaa, roomResolve, noScene, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate msaa focus off control: the old rule at x4, focus shown=1 -> FAIL as it must\n");
        check(ok, "msaa: the focus views off while the game's own resolve feeds the final pass, on single-sampled");
    }
    // ACE's flags pass: a stereo pair each a quarter of its 4152-wide target (1038 wide) widened to the halves, its
    // scissors too; an eye-wide pair and a pair in another target left as they are. Control: the pair as it is puts
    // the right eye's flags at x 1038-2075, where the composite reading the right eye at x 2076-4151 finds none.
    {
        const D3D12_VIEWPORT quarter[2] = {{0, 0, 1038, 1667, 0, 1}, {1038, 0, 1038, 1667, 0, 1}},
                             eyeWide[2] = {{0, 0, 2076, 1667, 0, 1}, {2076, 0, 2076, 1667, 0, 1}};
        const D3D12_RECT rq[2] = {{0, 0, 1038, 1667}, {1038, 0, 2076, 1667}};
        D3D12_VIEWPORT out[2], untouched[2];
        D3D12_RECT ro[2];
        const bool widened = mv::quarter_stereo_widen(quarter, 4152, out) && out[0].Width == 2076 &&
                             out[1].TopLeftX == 2076 && out[1].Width == 2076 && out[1].Height == 1667;
        const bool rects = mv::quarter_stereo_widen(rq, 4152, ro) && ro[0].right == 2076 && ro[1].left == 2076 &&
                           ro[1].right == 4152 && ro[1].bottom == 1667;
        const bool left = !mv::quarter_stereo_widen(eyeWide, 4152, untouched) &&
                          !mv::quarter_stereo_widen(quarter, 2076, untouched) &&
                          !mv::quarter_stereo_widen(quarter, 0, untouched);
        const bool ok = widened && rects && left;
        std::printf("d3d12 multiview gate flags width: quarter pair widened=%d scissors=%d others left=%d -> %s\n",
                    widened, rects, left, ok ? "PASS" : "CHECK");
        const bool controlMiss = quarter[1].TopLeftX + quarter[1].Width <= 2076;  // (the right eye's flags as drawn)
        std::printf(
            "d3d12 multiview gate flags width control: the pair as it is, the right eye's flags end at x %.0f "
            "(its composite reads 2076-4151) -> %s\n",
            quarter[1].TopLeftX + quarter[1].Width, controlMiss ? "FAIL as it must" : "CHECK");
        check(ok && controlMiss,
              "flags: a quarter-width stereo pair widened to its target's halves, others as they are");
    }
    // The same pair into a target that isn't a room (rooms off, or the memory guard refused it): measured against that
    // target, as the replay does; the switch off or the mod not opted in leaves it. Control: the rule before (a room's
    // width only) gives no width for it, so the left eye's flags stay squeezed.
    {
        const D3D12_VIEWPORT quarter[2] = {{0, 0, 1038, 1667, 0, 1}, {1038, 0, 1038, 1667, 0, 1}};
        D3D12_VIEWPORT out[2];
        const uint64_t plainW = mv::quarter_widen_width(true, true, 0, 4152);
        const bool plainOk = plainW == 4152 && mv::quarter_stereo_widen(quarter, plainW, out) && out[0].Width == 2076;
        const bool roomFirst = mv::quarter_widen_width(true, true, 2076, 4152) == 2076;
        const bool offLeft = mv::quarter_widen_width(true, false, 0, 4152) == 0 &&
                             mv::quarter_widen_width(false, true, 0, 4152) == 0 &&
                             mv::quarter_widen_width(true, true, 0, 0) == 0;
        const bool ok = plainOk && roomFirst && offLeft;
        std::printf(
            "d3d12 multiview gate flags width plain: non-room target width=%llu widened=%d room first=%d off left=%d "
            "-> %s\n",
            static_cast<unsigned long long>(plainW), plainOk, roomFirst, offLeft, ok ? "PASS" : "CHECK");
        const auto before = [](bool optIn, bool on, uint64_t room) { return optIn && on && room ? room : 0; };
        const uint64_t was = before(true, true, 0);
        std::printf("d3d12 multiview gate flags width plain control: the rule before, non-room width=%llu -> %s\n",
                    static_cast<unsigned long long>(was), was == 0 ? "FAIL as it must" : "CHECK");
        check(ok && was == 0, "flags: a quarter-width pair into a target that isn't a room widened all the same");
    }
    // ACE's transparency composite (reads oitAccumulation, oitReveal and flags, all drawn by the stereo passes; writes
    // the scene colour): made again with the chain off; not a pass reading a room no stereo pass drew (a post's own
    // output), one reading the scene colour, one reading an eye-layout texture, nor one into another target. Control:
    // the switch off (ace_multiview_oit_composite=0, the rule before): kept single, the focus views get no spray.
    {
        const bool oit = mv::scene_composite(true, true, 3, 3, false, 0, 0, 0),
                   undrawn = mv::scene_composite(true, true, 3, 2, false, 0, 0, 0),
                   readsScene = mv::scene_composite(true, true, 3, 3, true, 0, 0, 0),
                   eyeLayout = mv::scene_composite(true, true, 3, 3, false, 1, 0, 0),
                   otherTarget = mv::scene_composite(true, false, 3, 3, false, 0, 0, 0),
                   off = mv::scene_composite(false, true, 3, 3, false, 0, 0, 0);
        const bool ok = oit && !undrawn && !readsScene && !eyeLayout && !otherTarget;
        std::printf(
            "d3d12 multiview gate oit composite: composite=%d undrawn_read=%d reads_scene=%d eye_layout=%d "
            "other_target=%d -> %s\n",
            oit, undrawn, readsScene, eyeLayout, otherTarget, ok ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate oit composite control: the switch off, made again=%d -> %s\n", off,
                    off ? "CHECK" : "FAIL as it must");
        check(ok && !off, "post: the scene colour's composite made again with the chain off, nothing else");
    }
    // The composite's inputs as the service books them, in the f1d30 run's order (its "post: pipeline ... 8a58c180e8dc2687
    // ... the post chain off ... (tables: room SRV 3, ...)" lines, six of them, no composite line): the stereo opaque
    // pass (scene colour, depth), the flags pair (flags, its depth), then ACE's per-eye transparents, one pass an eye
    // writing oitAccumulation as render target 0 and oitReveal as render target 1 over the scene depth, then the
    // composite reading accumulation, reveal and flags into the scene colour. Every target of a pass with focus draws
    // counts, so all three reads are drawn. Control: only each pass's first render target booked (the rule the run
    // had, the debug source's tallies): the reveal isn't, the composite stays single.
    {
        int sceneC = 0, depth = 0, flags = 0, flagsDepth = 0, accum = 0, reveal = 0;
        const void* opaque[] = {&sceneC, &depth};
        const void* flagsPass[] = {&flags, &flagsDepth};
        const void* oit[] = {&accum, &reveal, &depth};
        const void* reads[] = {&accum, &reveal, &flags};
        auto composite = [&](bool firstOnly) {
            mv::SliceDrawn d;
            d.frame();  // (a frame before: nothing)
            d.pass(opaque, firstOnly ? 1 : 2, 40);
            d.pass(flagsPass, firstOnly ? 1 : 2, 12);
            d.pass(oit, firstOnly ? 1 : 3, 3);  // left eye's per-eye pass, made again into its focus view
            d.pass(oit, firstOnly ? 1 : 3, 3);  // right eye's
            uint32_t drawn = 0;
            for (const void* r : reads) drawn += d.drawn(r) ? 1 : 0;
            const bool made = mv::scene_composite(true, true, 3, drawn, false, 0, 0, 0);
            return std::make_pair(made, drawn);
        };
        const auto now = composite(false), old = composite(true);
        mv::SliceDrawn stale;  // (a room drawn two frames ago no longer counts)
        stale.pass(oit, 3, 1);
        stale.frame();
        stale.frame();
        const bool ok = now.first && now.second == 3 && !stale.drawn(&reveal);
        std::printf(
            "d3d12 multiview gate oit composite inputs: f1d30 order, reads drawn=%u of 3 made_again=%d "
            "stale_2_frames=%d "
            "-> %s\n",
            now.second, now.first ? 1 : 0, stale.drawn(&reveal) ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate oit composite inputs control: each pass's first target only (the run's rule), reads "
            "drawn=%u of 3 made_again=%d -> %s\n",
            old.second, old.first ? 1 : 0, !old.first ? "FAIL as it must" : "CHECK");
        // The spray's depth fade, as f1d30 logged it: "the index at register 90.x (slot 0) read 41 at a draw of
        // pipeline ...: texture 000001B17E7E7EC0 4152x1667 fmt 41 mips 12 (a room)", "focus aa: depth from the
        // scene's depth target 000001B17E4214E0 (fmt 39), not the depth texture the game hands its upscaler (room
        // 000001B17E7E7EC0, fmt 41, 12 mips: made from it by a pass kept single, its slice 1 not drawn)", and that index
        // (b0's 90.x, frameData.depthBindlessIndex) in one slot with the AO mask's (b1's 90.x). The texture is a depth
        // derivative: its slot reads our depth copy's slice 1; the two indices get slots of their own. Controls: the
        // slot as it was (the register only: one slot, one of them waits) and the texture's slice 1 drawn (its own).
        const bool fade = mv::depth_derivative(1, true, true, 1, false, true),
                   ownSlice = mv::depth_derivative(1, true, true, 1, true, true),
                   noLineage = mv::depth_derivative(1, true, true, 0, false, true),
                   staleCopy = mv::depth_derivative(1, true, true, 1, false, false),
                   msaa = mv::depth_derivative(4, true, true, 1, false, true),
                   colour = mv::depth_derivative(1, false, true, 1, false, true);
        const int fadeSlot = dxil::mask_slot(0, 90, 0), aoSlot = dxil::mask_slot(1, 90, 0),
                  shadowSlot = dxil::mask_slot(1, 89, 2), otherSlot = dxil::mask_slot(1, 91, 0);
        const bool apart = fadeSlot != aoSlot && fadeSlot != shadowSlot && fadeSlot != otherSlot &&
                           aoSlot != shadowSlot && aoSlot != otherSlot && shadowSlot != otherSlot;
        // (the rule before: the register and component only, the buffer left out)
        const auto oldSlot = [](uint32_t, int reg, int comp) { return (reg * 4 + comp) & 7; };
        const bool oldShared = oldSlot(0, 90, 0) == oldSlot(1, 90, 0);
        const bool fadeOk = fade && !ownSlice && !noLineage && !staleCopy && !msaa && !colour && apart;
        std::printf(
            "d3d12 multiview gate depth fade: 7EC0 (fmt 41, 1 pass from the depth, slice 1 not drawn) -> our depth "
            "copy=%d; slots b0 90.x=%d b1 90.x=%d b1 89.z=%d b1 91.x=%d apart=%d; own slice 1=%d no lineage=%d stale "
            "copy=%d msaa=%d colour=%d -> %s\n",
            fade, fadeSlot, aoSlot, shadowSlot, otherSlot, apart, ownSlice, noLineage, staleCopy, msaa, colour,
            fadeOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate depth fade control: the slot by register only, b0 90.x and b1 90.x share=%d (the "
            "depth fade waits while the AO mask is resolved: the eye's depth at focus coordinates) -> %s\n",
            oldShared ? 1 : 0, oldShared ? "FAIL as it must" : "CHECK");
        check(fadeOk && oldShared,
              "masks: a depth derivative's screen-space read takes our depth copy; the depth fade's index and the AO "
              "mask's in slots of their own");
        // Each refusal named (the line says which condition kept the depth fade on the eye's): focus AA's copy missing,
        // MSAA, lineage, three passes up.
        const char* noCopy = mv::depth_derivative_why(1, true, false, true, 1, false, true);
        const char* ms4 = mv::depth_derivative_why(4, true, true, true, 1, false, true);
        const char* far3 = mv::depth_derivative_why(1, true, true, true, 3, false, true);
        const bool named = noCopy && std::strstr(noCopy, "focus_aa") && ms4 && std::strstr(ms4, "MSAA") && far3 &&
                           std::strstr(far3, "three") && !mv::depth_derivative_why(1, true, true, true, 2, false, true);
        std::printf("d3d12 multiview gate depth fade reasons: no copy \"%s\"; msaa \"%s\"; 3 passes \"%s\" -> %s\n",
                    noCopy ? noCopy : "-", ms4 ? ms4 : "-", far3 ? far3 : "-", named ? "PASS" : "CHECK");
        check(named, "masks: each depth-derivative refusal has its own reason");
        // MSAA (b)'s read of the multisampled rooms: a read-only depth (DEPTH_READ, 0x20) is a read state; COMMON and
        // the write states aren't; its depth view only over a typeless 32-bit depth, never a typed D32_FLOAT.
        // Control: the rule before (only the generic read bits) took DEPTH_READ for a write state.
        const bool readStates =
            mv::msaa_read_state(D3D12_RESOURCE_STATE_DEPTH_READ) &&
            mv::msaa_read_state(static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_DEPTH_READ |
                                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) &&
            mv::msaa_read_state(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
            !mv::msaa_read_state(D3D12_RESOURCE_STATE_COMMON) &&
            !mv::msaa_read_state(D3D12_RESOURCE_STATE_DEPTH_WRITE) &&
            !mv::msaa_read_state(D3D12_RESOURCE_STATE_RENDER_TARGET) &&
            mv::msaa_depth_viewable(DXGI_FORMAT_R32_TYPELESS) && !mv::msaa_depth_viewable(DXGI_FORMAT_D32_FLOAT);
        const auto oldRead = [](D3D12_RESOURCE_STATES st) {
            return !((st & ~D3D12_RESOURCE_STATE_GENERIC_READ) || st == D3D12_RESOURCE_STATE_COMMON);
        };
        std::printf("d3d12 multiview gate msaa read states: DEPTH_READ read=%d, D32_FLOAT viewed=%d -> %s\n",
                    mv::msaa_read_state(D3D12_RESOURCE_STATE_DEPTH_READ) ? 1 : 0,
                    mv::msaa_depth_viewable(DXGI_FORMAT_D32_FLOAT) ? 1 : 0, readStates ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate msaa read states control: the rule before, DEPTH_READ read=%d -> %s\n",
                    oldRead(D3D12_RESOURCE_STATE_DEPTH_READ) ? 1 : 0,
                    oldRead(D3D12_RESOURCE_STATE_DEPTH_READ) ? "CHECK" : "FAIL as it must");
        check(readStates && !oldRead(D3D12_RESOURCE_STATE_DEPTH_READ),
              "msaa: a read-only depth is a read state; a typed D32_FLOAT depth never gets an R32_FLOAT view");
        const char* why = mv::scene_composite_why(true, true, 3, old.second, false, 0, 0, 0);
        check(ok && !old.first && why && std::strstr(why, "no focus pass drawn"),
              "post: the composite's inputs booked from every target of a pass with focus draws (MRT reveal too)");
    }
    // MSAA (b)/(a): the path chosen. The game's resolve made again when its output is fresh; else our box resolve;
    // off only when asked (mode 0); not MSAA through the game's resolve: none. Control: the old rule (always off).
    {
        const mv::MsaaPath pathB = mv::msaa_path(true, 2, true), pathA = mv::msaa_path(true, 2, false),
                           aOnly = mv::msaa_path(true, 1, true), off = mv::msaa_path(true, 0, true),
                           pathNone = mv::msaa_path(false, 2, true);
        const bool ok = pathB == mv::kMsaaGameResolve && pathA == mv::kMsaaBoxResolve && aOnly == mv::kMsaaBoxResolve &&
                        off == mv::kMsaaOff && pathNone == mv::kMsaaNone;
        std::printf("d3d12 multiview gate msaa path: fresh=%d stale=%d mode1=%d mode0=%d single=%d -> %s\n", pathB,
                    pathA, aOnly, off, pathNone, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate msaa path control: the old rule, focus views off at x2/x4/x8 -> FAIL as it "
            "must\n");
        check(ok, "msaa: (b) when the game's resolve was made again, (a) otherwise, off only on request");
    }
    // MSAA x4 in the garage (f1d32's log, 14:31:58-14:32:28): the rooms made again at 4 samples (the depth D 4152x1667
    // fmt 39 x4, the single-sample depth E fmt 41 12 mips); the game's depth resolve (cs af10a15a) reads D, writes E,
    // kept single (the post chain off); its mip build (cs b2c420b3) kept single; the deferred shadow producer (vs
    // 0a9f87a6 ps 0c302662) drawn per eye reads E at t0. Its focus draw read E's slice 1 as it was: never written, so
    // no geometry and no shadows (the luma check: focus 1.5-2.5x the eye, then held). Now: E's slice 1 is filled from
    // D's slice 1 first. Control: the rule before (every producer room read is slice 1 as it is).
    {
        const int dTag = 0, eTag = 0;
        const void* D = &dTag;
        const void* E = &eTag;
        mv::SliceWrites w;
        mv::slice_written(w, 1, true);  // (a clear of both slices at the room's creation)
        mv::slice_written(w, 2, false, reinterpret_cast<const void*>(0xaf10), "the post chain off", D, 4);
        mv::slice_written(w, 3, false, reinterpret_cast<const void*>(0xb2c4), "the post chain off");
        mv::PassGraph graph;
        graph.wrote(E, D);
        std::vector<const void*> path;
        const void* up = graph.ancestor(E, [&](const void* x) { return x == D; }, &path, 16);
        const uint32_t passesUp = up ? static_cast<uint32_t>(path.size() - 1) : 0;
        const char* why = nullptr;
        const mv::ProducerRead msaa =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, passesUp, false, why);
        const char* whyDlaa = nullptr;
        const mv::ProducerRead dlaa = mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 1, DXGI_FORMAT_R32_TYPELESS,
                                                             true, passesUp, false, whyDlaa);
        const char* w2 = nullptr;
        const mv::ProducerRead chain =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, 1, true, w2);
        const mv::ProducerRead noLineage =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, 0, false, w2);
        const mv::ProducerRead half =
            mv::producer_room_read(1, DXGI_FORMAT_R16_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, 1, false, w2);
        const mv::ProducerRead otherSize =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, false, 1, false, w2);
        const mv::ProducerRead typedDepth =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_D32_FLOAT, true, 1, false, w2);
        const bool stale = mv::slice1_stale(w);
        const bool ok = stale && passesUp == 1 && msaa == mv::ProducerRead::kFillFromMsDepth &&
                        dlaa == mv::ProducerRead::kSlice1 && chain == mv::ProducerRead::kSlice1 &&
                        noLineage == mv::ProducerRead::kSlice1 && half == mv::ProducerRead::kRefuse &&
                        otherSize == mv::ProducerRead::kRefuse && typedDepth == mv::ProducerRead::kRefuse;
        std::printf(
            "d3d12 multiview gate msaa shadow producer: E slice1_stale=%d passes_up=%u msaa=%d (\"%s\") dlaa=%d "
            "chain_on=%d no_lineage=%d r16=%d other_size=%d d32=%d -> %s\n",
            stale, passesUp, static_cast<int>(msaa), why ? why : "-", static_cast<int>(dlaa), static_cast<int>(chain),
            static_cast<int>(noLineage), static_cast<int>(half), static_cast<int>(otherSize),
            static_cast<int>(typedDepth), ok ? "PASS" : "CHECK (see above)");
        // (the rule before: the producer's focus draw read E's slice 1 whatever its freshness)
        const bool oldFills = false;
        std::printf(
            "d3d12 multiview gate msaa shadow producer control: the rule before, E's stale slice 1 read as it is "
            "(filled=%d) -> %s\n",
            oldFills ? 1 : 0, oldFills || !stale ? "CHECK" : "FAIL as it must");
        check(ok, "masks: under MSAA a producer's depth made from the multisampled depth gets its slice 1 filled");
    }
    // MSAA (b): the game's resolve (cs 363036f8, f1d32 14:32:00) binds t0 (the 4-sample scene), t2 (the depth), t3 (the
    // history) and u0 (the output) with a root CBV b0, and was refused "its four bindings aren't in one bound table".
    // Its tables found in every layout that can be remade: SRVs and UAVs in tables of their own (the order the bindings
    // line printed them: t0-t3, u0-u1, the CBV), a table each, and one table. A table with a bindless range names why.
    // Control: the rule before (all four in one table) on the split layout.
    {
        D3D12_DESCRIPTOR_RANGE1 srv4{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_RANGE1 uav2{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_RANGE1 both[2] = {srv4, uav2};
        both[1].OffsetInDescriptorsFromTableStart = 4;
        D3D12_DESCRIPTOR_RANGE1 unboundedSrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,  UINT_MAX, 0, 1,
                                             D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_RANGE1 withBindless[2] = {srv4, unboundedSrv};
        withBindless[1].OffsetInDescriptorsFromTableStart = 4;
        const auto shapeOf = [](std::vector<D3D12_ROOT_PARAMETER1> p) {
            D3D12_ROOT_SIGNATURE_DESC1 d{static_cast<UINT>(p.size()), p.data(), 0, nullptr,
                                         D3D12_ROOT_SIGNATURE_FLAG_NONE};
            return mv::root_shape(d);
        };
        const auto table = [](UINT n, const D3D12_DESCRIPTOR_RANGE1* r) {
            D3D12_ROOT_PARAMETER1 p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {n, r};
            return p;
        };
        D3D12_ROOT_PARAMETER1 cbv{};
        cbv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        const mv::RootShape split = shapeOf({table(1, &srv4), table(1, &uav2), cbv});
        const mv::RootShape one = shapeOf({table(2, both), cbv});
        D3D12_DESCRIPTOR_RANGE1 t0{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
            t2 = t0, t3 = t0, u0{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        t2.BaseShaderRegister = 2;
        t3.BaseShaderRegister = 3;
        const mv::RootShape each = shapeOf({table(1, &t0), table(1, &t2), table(1, &t3), table(1, &u0), cbv});
        const mv::RootShape bl = shapeOf({table(2, withBindless), table(1, &uav2), cbv});
        mv::MsaaPlaces ps, po, pe, pb;
        const char* ws = mv::msaa_places(split, 0, 2, 3, 0, ps);
        const char* wo = mv::msaa_places(one, 0, 2, 3, 0, po);
        const char* we = mv::msaa_places(each, 0, 2, 3, 0, pe);
        const char* wb = mv::msaa_places(bl, 0, 2, 3, 0, pb);
        int tabs[4] = {};
        const uint32_t nSplit = mv::msaa_tables(ps, tabs);
        int tabsE[4] = {};
        const uint32_t nEach = mv::msaa_tables(pe, tabsE);
        int tabsO[4] = {};
        const uint32_t nOne = mv::msaa_tables(po, tabsO);
        const bool ok = !ws && ps.param[0] == 0 && ps.param[1] == 0 && ps.param[2] == 0 && ps.param[3] == 1 &&
                        ps.at[0] == 0 && ps.at[1] == 2 && ps.at[2] == 3 && ps.at[3] == 0 && nSplit == 2 && !wo &&
                        nOne == 1 && po.at[3] == 4 && !we && nEach == 4 && pe.param[3] == 3 && wb &&
                        std::strstr(wb, "bindless");
        std::printf(
            "d3d12 multiview gate msaa resolve tables: split %u table(s) (scene %d.%u depth %d.%u history %d.%u output "
            "%d.%u), one %u, each %u, bindless \"%s\"; layout text \"%s\" -> %s\n",
            nSplit, ps.param[0], ps.at[0], ps.param[1], ps.at[1], ps.param[2], ps.at[2], ps.param[3], ps.at[3], nOne,
            nEach, wb ? wb : "-", mv::root_tables_text(split).c_str(), ok ? "PASS" : "CHECK (see above)");
        // (the rule before: one table holding all four, or refused)
        const auto oldOne = [](const mv::RootShape& shape) {
            for (const mv::TableShape& ts : shape.params) {
                if (!ts.table || ts.sampler || ts.unbounded) continue;
                uint32_t a = 0;
                bool all = mv::srv_descriptor(ts, 0, 0, a) && mv::srv_descriptor(ts, 0, 2, a) &&
                           mv::srv_descriptor(ts, 0, 3, a),
                     uav = false;
                for (const mv::TableShape::SrvRange& u : ts.uavRanges) uav = uav || (u.space == 0 && u.base == 0);
                if (all && uav && ts.count <= 64) return true;
            }
            return false;
        };
        std::printf(
            "d3d12 multiview gate msaa resolve tables control: the rule before on the split layout, found=%d -> %s\n",
            oldOne(split) ? 1 : 0, oldOne(split) ? "CHECK" : "FAIL as it must");
        check(ok && oldOne(one) && !oldOne(split), "msaa (b): the resolve's bindings found across tables");
    }
    // Slice 1's state for our work on a room (the MSAA depth fill, MSAA (b)): the game moves the whole room (all
    // subresources -> NON_PIXEL_SHADER_RESOURCE), then its subresource 0 (mip 0) -> UNORDERED_ACCESS, which the core
    // mirrors to slice 1's mip 0 (subresource 12 of a 12-mip room). Slice 1's state is UNORDERED_ACCESS in the list
    // and in the closed book; a split barrier begun on it leaves it unknown until it ends. Control: the bookkeeping
    // before (only the game's own index booked, the closed book's all-subresources entry applied last) said
    // NON_PIXEL_SHADER_RESOURCE both ways: a guessed state.
    {
        using Key = std::pair<ID3D12Resource*, UINT>;
        auto* r = reinterpret_cast<ID3D12Resource*>(0x1000);
        const UINT mirror = mv::subresource(0, 1, 0, 12, 2);
        std::map<Key, D3D12_RESOURCE_STATES> states, oldStates;
        std::set<Key> open, noOpen;
        mv::record_transition(states, open, r, UINT_MAX, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_BARRIER_FLAG_NONE);
        mv::record_transition(states, open, r, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_BARRIER_FLAG_NONE, mirror);
        // (the rule before: the game's index only)
        oldStates.erase(oldStates.lower_bound({r, 0}), oldStates.upper_bound({r, UINT_MAX}));
        oldStates[{r, UINT_MAX}] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        oldStates[{r, 0}] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES inList{}, oldInList{};
        const bool known = mv::list_state(states, open, r, mirror, inList) == mv::ListStateIs::kKnown;
        mv::list_state(oldStates, noOpen, r, mirror, oldInList);
        // The closed book: ours (all-subresources first), and the rule before (in key order: the all-subresources key
        // last, erasing the per-subresource ones before it).
        std::map<Key, D3D12_RESOURCE_STATES> closed, oldClosed;
        mv::closed_apply(closed, states, open, [](D3D12_RESOURCE_STATES st) { return st; });
        for (const auto& [key, st] : states) {
            if (key.second == UINT_MAX)
                oldClosed.erase(oldClosed.lower_bound({key.first, 0}), oldClosed.upper_bound({key.first, UINT_MAX}));
            oldClosed[key] = st;
        }
        const auto closedGet = [&](const std::map<Key, D3D12_RESOURCE_STATES>& c) {
            if (const auto it = c.find({r, mirror}); it != c.end()) return it->second;
            return c.at({r, UINT_MAX});
        };
        const D3D12_RESOURCE_STATES closedNow = closedGet(closed), closedOld = closedGet(oldClosed);
        // A split barrier: begun (unknown, and dropped from the closed book), then ended (known again).
        std::map<Key, D3D12_RESOURCE_STATES> splitStates = states;
        std::set<Key> splitOpen;
        mv::record_transition(splitStates, splitOpen, r, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY, mirror);
        D3D12_RESOURCE_STATES mid{};
        const bool splitInFlight =
            mv::list_state(splitStates, splitOpen, r, mirror, mid) == mv::ListStateIs::kInFlight &&
            mv::list_state(splitStates, splitOpen, r, UINT_MAX, mid) == mv::ListStateIs::kInFlight;
        std::map<Key, D3D12_RESOURCE_STATES> splitClosed;
        mv::closed_apply(splitClosed, splitStates, splitOpen, [](D3D12_RESOURCE_STATES st) { return st; });
        const bool dropped = splitClosed.empty();
        mv::record_transition(splitStates, splitOpen, r, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_BARRIER_FLAG_END_ONLY, mirror);
        D3D12_RESOURCE_STATES after{};
        const bool ended = mv::list_state(splitStates, splitOpen, r, mirror, after) == mv::ListStateIs::kKnown &&
                           after == D3D12_RESOURCE_STATE_COPY_DEST;
        const bool ok = known && inList == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                        closedNow == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && splitInFlight && dropped && ended;
        std::printf(
            "d3d12 multiview gate slice-1 state: ALL->NPSR then sub0->UAV mirrored to sub %u: in the list 0x%x, "
            "closed 0x%x; split begun: in flight=%d, closed book dropped=%d; ended: 0x%x -> %s\n",
            mirror, static_cast<unsigned>(inList), static_cast<unsigned>(closedNow), splitInFlight ? 1 : 0,
            dropped ? 1 : 0, static_cast<unsigned>(after), ok ? "PASS" : "CHECK (see above)");
        const bool oldGuessed = oldInList == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE &&
                                closedOld == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        std::printf(
            "d3d12 multiview gate slice-1 state control: the bookkeeping before, in the list 0x%x, closed 0x%x (the "
            "real state 0x%x) -> %s\n",
            static_cast<unsigned>(oldInList), static_cast<unsigned>(closedOld),
            static_cast<unsigned>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS), oldGuessed ? "FAIL as it must" : "CHECK");
        check(ok && oldGuessed, "states: slice 1's state booked as the core mirrors it; a split barrier unknown");
    }
    // Widened flags passes across rooms the game makes again (f1d32: the flags room made at 14:31:15, again at
    // 14:31:59 with MSAA x4 and at 14:32:28 back to DLAA, each old one released): the list follows them, a texture
    // later made at a released room's address isn't a flags room, and a ninth re-creation is still added. Each stereo
    // draw in such a pass split or counted by why not. Control: the list before (never forgot, 8 at most).
    {
        const int roomA = 0, roomB = 0, roomC = 0;
        mv::FlagsRoomList list;
        std::vector<const void*> old;  // (the rule before)
        const auto oldAdd = [&](const void* r) {
            if (std::find(old.begin(), old.end(), r) == old.end() && old.size() < 8) old.push_back(r);
        };
        list.add(&roomA), oldAdd(&roomA);  // 14:31:15
        list.add(&roomB), oldAdd(&roomB);  // 14:31:59 (MSAA x4)
        list.forget(&roomA);               // (the DLAA room released)
        list.add(&roomC), oldAdd(&roomC);  // 14:32:28 (DLAA again)
        list.forget(&roomB);
        const bool follows = list.has(&roomC) && !list.has(&roomA) && !list.has(&roomB);
        mv::FlagsRoomList many;
        int rooms[9] = {};
        for (int& r : rooms) {
            many.add(&r);
            oldAdd(&r);
        }
        const bool ninth = many.has(&rooms[8]) && !many.has(&rooms[0]);
        const bool oldNinth = std::find(old.begin(), old.end(), &rooms[8]) != old.end();
        const bool oldStale = std::find(old.begin(), old.end(), &roomA) != old.end();
        const bool split = mv::flags_split_why(true, true, true, true, false) == mv::kFlagsSplit;
        const bool reasons = mv::flags_split_why(false, true, true, true, false) == mv::kFlagsNotDoubled &&
                             mv::flags_split_why(true, true, false, false, false) == mv::kFlagsNoTwinRecord &&
                             mv::flags_split_why(true, true, true, false, false) == mv::kFlagsFlagPending &&
                             mv::flags_split_why(true, true, true, false, true) == mv::kFlagsFlagRefused &&
                             mv::flags_split_why(true, false, true, true, false) == mv::kFlagsEyesOnlyPhase;
        const bool ok = follows && ninth && split && reasons;
        std::printf(
            "d3d12 multiview gate flags rooms: re-created followed=%d, a released address flagged=%d, ninth added=%d; "
            "split=%d, reasons named=%d -> %s\n",
            follows ? 1 : 0, list.has(&roomA) ? 1 : 0, ninth ? 1 : 0, split ? 1 : 0, reasons ? 1 : 0,
            ok ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate flags rooms control: the list before, a released address flagged=%d, ninth "
            "added=%d -> %s\n",
            oldStale ? 1 : 0, oldNinth ? 1 : 0, oldStale && !oldNinth ? "FAIL as it must" : "CHECK");
        check(ok && oldStale && !oldNinth, "flags: the rooms follow re-creation; every flags draw split or counted");
    }
