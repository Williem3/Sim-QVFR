// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus texture copies, live size changes, the memory guard and failed creations, the sets' lifetimes, then
// the coverage gate and the debug compose image.
            // A room-to-room copy (the scene colour into another room, whole): its focus texture copied too.
            D3D12_RESOURCE_DESC cd2 = colour->GetDesc();
            ComPtr<ID3D12Resource> colour2;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd2, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&colour2));
            mv::frame_from(g, 3.0, 0);  // (a room came: the set made again at once, the others kept)
            ComPtr<ID3D12Resource> ct2 = mv::focus_texture_of(colour2.Get());
            const bool kept = mv::focus_texture_of(colour.Get()) == ct.Get();
            int copyWrong = -1, copyErr = -1;
            if (ct2) {
                rec(r.list.Get(), r.allocator.Get(), 0);
                submit(r.list.Get());
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION to{colour2.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                    from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                submit(r.list.Get());
                UINT w = 0, h = 0;
                copyWrong = wrong_focus_in(tex_px(ct2.Get(), w, h), w, h, big);
                copyErr = errors("focus textures: a room-to-room copy");
            }
            const bool copyOk = ct2 && kept && copyWrong == 0 && copyErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures copy: new_room_texture=%d others_kept=%d copy_wrong=%d "
                "errors=%d -> %s\n",
                ct2 ? 1 : 0, kept ? 1 : 0, copyWrong, copyErr, copyOk ? "PASS" : "CHECK (see the numbers)");
            check(copyOk,
                  "focus textures: a room made later gets its texture at once; a room-to-room copy copies them");
            colour2.Reset();
            mv::frame_from(g, 3.0, 0);  // (the room gone: the set made again without it)

            // Live size changes with a list recorded before each and submitted after: it draws where its own set (or
            // slice 1) is, at its own size. 96 -> fits (32) -> 112 -> fits.
            rec(l2.Get(), a2.Get(), 0);  // recorded with the 96 set
            mv::frame_from(g, 1.0, 0);   // fits: the set let go (the list keeps its own alive)
            const bool dropped = !mv::focus_texture_of(colour.Get());
            submit(l2.Get());
            UINT w = 0, h = 0;
            const int oldListWrong = wrong_focus_in(tex_px(ct.Get(), w, h), w, h, big);
            record(true);  // (slice 1 at 32, as before)
            const int sliceWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            rec(l2.Get(), a2.Get(), 0);  // recorded in slice 1 at 32
            mv::frame_from(g, 3.5, 0);   // 112: a new set
            submit(l2.Get());
            const int beforeWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            ComPtr<ID3D12Resource> ct3 = mv::focus_texture_of(colour.Get());
            uint32_t fw3 = 0, fh3 = 0;
            mv::focus_textures_size(fw3, fh3);
            int newWrong = -1;
            if (ct3) {
                rec(r.list.Get(), r.allocator.Get(), 0);
                submit(r.list.Get());
                const std::vector<float> px3 = tex_px(ct3.Get(), w, h);
                newWrong = wrong_focus_in(px3, w, h, focus_geometry(3.5, fw3, fh3));
            }
            mv::frame_from(g, 1.0, 0);
            record(true);
            const int backWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            const int liveErr = errors("focus textures: live size changes");
            const bool liveOk = dropped && oldListWrong == 0 && sliceWrong == 0 && beforeWrong == 0 && ct3 &&
                                fw3 == 112 && newWrong == 0 && backWrong == 0 && liveErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures live: 96 list after drop wrong=%d, slice 1 at 32 wrong=%d, a "
                "slice-1 "
                "list submitted after the 112 set wrong=%d, 112 wrong=%d (made %ux%u), back to 32 wrong=%d, errors=%d "
                "-> "
                "%s\n",
                oldListWrong, sliceWrong, beforeWrong, newWrong, fw3, fh3, backWrong, liveErr,
                liveOk ? "PASS" : "CHECK (see the numbers)");
            check(liveOk,
                  "focus textures: fits -> larger -> fits, each list drawn where and at the size its own reset took");
            if (!liveOk) log_print("focus textures:");  // (what the service decided at each change)

            // Past the guard (85% of 1000 MB with 900 used): made all the same, counted for the mod's notice.
            const uint64_t past0 = mv::count(mv::kFocusTexturesPastGuard);
            mv::vram_test(900ull << 20, 1000ull << 20);
            mv::frame_from(g, 3.0, 0);
            const bool pastMade = mv::focus_texture_of(colour.Get()) != nullptr;
            const uint64_t pastN = mv::count(mv::kFocusTexturesPastGuard) - past0;
            mv::vram_test(0, 0);
            mv::frame_from(g, 1.0, 0);
            std::printf("d3d12 multiview gate focus-textures guard: made=%d counted_past=%llu -> %s\n",
                        pastMade ? 1 : 0, static_cast<unsigned long long>(pastN),
                        pastMade && pastN == 1 ? "PASS" : "CHECK");
            check(pastMade && pastN == 1, "focus textures: made past the memory guard, never smaller, counted");

            // A creation that fails: slice 1's capped size, said; the next size made.
            const uint64_t failed0 = mv::count(mv::kFocusTexturesFailed);
            mv::focus_textures_fail_next(1);
            mv::frame_from(g, 3.0, 0);
            const bool none = !mv::focus_texture_of(colour.Get());
            record(true);
            const int cappedWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), capped);
            mv::frame_from(g, 2.5, 0);  // (another size: asked again at once)
            ComPtr<ID3D12Resource> ct4 = mv::focus_texture_of(colour.Get());
            int recoverWrong = -1;
            uint32_t fw4 = 0, fh4 = 0;
            mv::focus_textures_size(fw4, fh4);
            if (ct4) {
                rec(r.list.Get(), r.allocator.Get(), 0);
                submit(r.list.Get());
                const std::vector<float> px4 = tex_px(ct4.Get(), w, h);
                recoverWrong = wrong_focus_in(px4, w, h, focus_geometry(2.5, fw4, fh4));
            }
            const int failErr = errors("focus textures: a failed creation");
            const bool failOk = none && mv::count(mv::kFocusTexturesFailed) == failed0 + 1 && cappedWrong == 0 && ct4 &&
                                recoverWrong == 0 && failErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures failure: none_made=%d counted=%llu capped_slice1_wrong=%d "
                "recovered=%d "
                "(%ux%u, wrong %d) errors=%d -> %s\n",
                none ? 1 : 0, static_cast<unsigned long long>(mv::count(mv::kFocusTexturesFailed) - failed0),
                cappedWrong, ct4 ? 1 : 0, fw4, fh4, recoverWrong, failErr, failOk ? "PASS" : "CHECK (see the numbers)");
            check(failOk, "focus textures: a failed creation draws slice 1 at its capped size, then recovers");
            {  // A growing set that fails while the 80 set is in use: that set let go in the same frame, slice 1 whole at
                // its capped size from the next list on; asked again once the old set is freed (the grave's frames), made.
                const uint64_t f0 = mv::count(mv::kFocusTexturesFailed);
                mv::focus_textures_fail_next(1);
                mv::frame_from(g, 3.5, 0);  // (112: fails)
                const bool gone = !mv::focus_texture_of(colour.Get());
                record(true);
                const int growCapped = wrong_focus_pixels(read_slice(r, colour.Get(), 1), focus_geometry(3.5, 0, 0));
                const int growEyes = wrong_eyes();
                bool againMade = false;
                for (int i = 0; i < 20 && !againMade; ++i) {  // (no size change: only the once-only retry can make it)
                    mv::frame_from(g, 3.5, 0);
                    againMade = mv::focus_texture_of(colour.Get()) != nullptr;
                }
                uint32_t gw = 0, gh = 0;
                mv::focus_textures_size(gw, gh);
                const int growErr = errors("focus textures: a growing set that failed");
                const bool growOk = gone && growCapped == 0 && growEyes == 0 && againMade && gw == 112 &&
                                    mv::count(mv::kFocusTexturesFailed) == f0 + 1 && growErr == 0;
                std::printf(
                    "d3d12 multiview gate focus-textures grow failure: old_set_let_go=%d capped_slice1_wrong=%d "
                    "eyes_wrong=%d "
                    "made_after_free=%d (%ux%u) counted=%llu errors=%d -> %s\n",
                    gone ? 1 : 0, growCapped, growEyes, againMade ? 1 : 0, gw, gh,
                    static_cast<unsigned long long>(mv::count(mv::kFocusTexturesFailed) - f0), growErr,
                    growOk ? "PASS" : "CHECK (see the numbers)");
                check(growOk,
                      "focus textures: a failed larger set shows slice 1 whole at the capped size at once, then is "
                      "made once the old set is freed");
            }

            {  // A list holds its set only as long as it may need it: one used and submitted, then left idle, and one
                // reset and closed without use let it go; after a size change the old textures are released within
                // the grave's frames. A list executed again without a reset after its set went: counted, said.
                // Control: every list keeps its set to its next reset: never released.
                ComPtr<ID3D12CommandAllocator> a3, a4;
                ComPtr<ID3D12GraphicsCommandList> l3, l4;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a3));
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a4));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a3.Get(), nullptr, IID_PPV_ARGS(&l3));
                l3->Close();
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a4.Get(), nullptr, IID_PPV_ARGS(&l4));
                l4->Close();
                // frames until the watched texture is gone after the size change (-1: not within 40)
                auto lifetime = [&](bool keep, uint64_t& reexec, int& reexecLines) {
                    mv::focus_textures_keep_list_sets(keep);
                    mv::frame_from(g, 3.0, 0);  // (a 96 set: fresh after the 112 one)
                    const auto gone = watch_release(mv::focus_texture_of(colour.Get()));
                    const bool watched = gone != nullptr;
                    const uint64_t re0 = mv::focus_textures_reexecuted();
                    const int lines0 = log_count_here("executed again without a reset after set");
                    rec(l3.Get(), a3.Get(), 0);  // used, submitted, left idle
                    submit(l3.Get());
                    submit(l3.Get());  // (again, no reset: its set still alive, the case only counted)
                    reexec = mv::focus_textures_reexecuted() - re0;
                    reexecLines = log_count_here("executed again without a reset after set") - lines0;
                    a4->Reset();  // reset and closed without use
                    l4->Reset(a4.Get(), nullptr);
                    l4->Close();
                    mv::frame_from(g, 3.5, 0);  // a size change: 112
                    int n = -1;
                    for (int i = 0; i < 40 && watched; ++i) {
                        mv::frame_from(g, 3.5, 0);
                        if (gone->load()) {
                            n = i + 1;
                            break;
                        }
                    }
                    mv::focus_textures_keep_list_sets(false);
                    a3->Reset();  // (the control's lists let theirs go)
                    l3->Reset(a3.Get(), nullptr);
                    l3->Close();
                    a4->Reset();
                    l4->Reset(a4.Get(), nullptr);
                    l4->Close();
                    for (int i = 0; i < 20; ++i) mv::frame_from(g, 3.5, 0);
                    return watched ? n : -2;
                };
                uint64_t reexec = 0, reexecCtl = 0;
                int reexecLines = 0, reexecLinesCtl = 0;
                const int freedIn = lifetime(false, reexec, reexecLines);
                const int lifeErr = errors("focus textures: lists let their set go");
                const int freedCtl = lifetime(true, reexecCtl, reexecLinesCtl);
                const bool lifeOk = freedIn > 0 && freedIn <= 16 + 3 && reexec == 1 && reexecLines >= 1 && !lifeErr;
                std::printf(
                    "d3d12 multiview gate focus-textures lifetime: old 96 textures freed %d frames after the size "
                    "change (grave 16), executed again without a reset counted=%llu said=%d, errors=%d -> %s\n",
                    freedIn, static_cast<unsigned long long>(reexec), reexecLines, lifeErr,
                    lifeOk ? "PASS" : "CHECK (see the numbers)");
                std::printf("     log: %s\n", log_last_here("executed again without a reset after set").c_str());
                std::printf(
                    "d3d12 multiview gate focus-textures lifetime control: every list keeps its set, freed in %d "
                    "frames -> %s\n",
                    freedCtl, freedCtl < 0 ? "FAIL as it must" : "CHECK (freed all the same)");
                check(lifeOk && freedCtl < 0,
                      "focus textures: a list submitted, or closed without use, lets its set go: the old textures "
                      "freed within the grave's frames; executed again without a reset: counted and said");

                // A list that used a set, closed and not submitted, keeps it (it may still be executed): said 64
                // frames after the set was replaced; submitted then, it draws, and the set goes. Control: the same
                // list submitted before the size change: nothing held, no line.
                auto held = [&](bool submitFirst, int& lines, bool& keptWhileHeld) {
                    mv::frame_from(g, 3.0, 0);
                    auto gone = watch_release(mv::focus_texture_of(colour.Get()));
                    if (!gone) gone = std::make_shared<std::atomic<bool>>(false);  // (not watched: never "freed")
                    const int l0 = log_count_here("replaced 64 frames ago is still held by 1 list(s)");
                    rec(l3.Get(), a3.Get(), 0);
                    if (submitFirst) submit(l3.Get());
                    mv::frame_from(g, 3.5, 0);
                    for (int i = 0; i < 70; ++i) mv::frame_from(g, 3.5, 0);
                    lines = log_count_here("replaced 64 frames ago is still held by 1 list(s)") - l0;
                    keptWhileHeld = !gone->load();
                    if (!submitFirst) submit(l3.Get());  // (its textures alive: a valid execution)
                    for (int i = 0; i < 20 && !gone->load(); ++i) mv::frame_from(g, 3.5, 0);
                    return gone->load();
                };
                int heldLines = 0, heldLinesCtl = 0;
                bool heldKept = false, keptCtl = false;
                const bool heldFreed = held(false, heldLines, heldKept);
                const int heldErr = errors("focus textures: a closed list holding its set");
                const bool ctlFreed = held(true, heldLinesCtl, keptCtl);
                const bool heldOk = heldLines == 1 && heldKept && heldFreed && !heldErr;
                std::printf(
                    "d3d12 multiview gate focus-textures held: a closed list kept its set=%d, said=%d, freed once "
                    "submitted=%d, errors=%d -> %s\n",
                    heldKept ? 1 : 0, heldLines, heldFreed ? 1 : 0, heldErr,
                    heldOk ? "PASS" : "CHECK (see the numbers)");
                std::printf("     log: %s\n", log_last_here("replaced 64 frames ago is still held by").c_str());
                std::printf(
                    "d3d12 multiview gate focus-textures held control: the list submitted first, said=%d kept=%d "
                    "-> %s\n",
                    heldLinesCtl, keptCtl ? 1 : 0, heldLinesCtl == 0 && !keptCtl ? "FAIL as it must" : "CHECK");
                check(heldOk && heldLinesCtl == 0 && !keptCtl && ctlFreed,
                      "focus textures: a list closed and not submitted keeps its set (said after 64 frames), lets "
                      "it go once submitted");
            }
            {  // Rooms of another size change nothing; a check that reuses every texture keeps the set and its epoch;
                // a set made again with nothing new isn't past the guard. Controls: the rule before each.
                auto otherRoom = [&](uint32_t oldBits, uint64_t& makes, bool& sameEpoch, int& keptLines) {
                    mv::focus_textures_old_rooms_rule(oldBits);
                    mv::frame_from(g, 3.0, 0);
                    mv::frame_from(g, 3.0, 0);
                    const uint64_t e0 = mv::focus_textures_epoch(), m0 = mv::focus_textures_makes();
                    const int k0 = log_count_here("every texture of set");
                    uint32_t ow = 0, oh = 0, tw = 0, th = 0;
                    mv::focus_textures_room_eye(kEye / 2, kEye / 2, ow, oh);  // (rooms made now: another eye's)
                    D3D12_RESOURCE_DESC od = colour->GetDesc();
                    od.Width = kEye, od.Height = kEye / 2;
                    ComPtr<ID3D12Resource> other;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&other));
                    mv::focus_textures_room_eye(ow, oh, tw, th);
                    mv::frame_from(g, 3.0, 0);
                    other.Reset();
                    mv::frame_from(g, 3.0, 0);
                    makes = mv::focus_textures_makes() - m0;
                    sameEpoch = e0 && mv::focus_textures_epoch() == e0;
                    keptLines = log_count_here("every texture of set") - k0;
                    mv::focus_textures_old_rooms_rule(0);
                };
                uint64_t mk = 0, mkCtl = 0, mkKeep = 0, mkKeepCtl = 0;
                bool same = false, sameCtl = false, sameKeep = false, sameKeepCtl = false;
                int kl = 0, klCtl = 0, klKeep = 0, klKeepCtl = 0;
                otherRoom(0, mk, same, kl);
                otherRoom(1, mkCtl, sameCtl, klCtl);                  // (rooms of every size counted)
                otherRoom(1, mkKeep, sameKeep, klKeep);               // (... and the set made: every texture reused)
                otherRoom(1 | 2, mkKeepCtl, sameKeepCtl, klKeepCtl);  // (... and no set kept)
                const int roomErr = errors("focus textures: rooms of another size");
                const bool otherOk = mk == 0 && same && !roomErr;
                std::printf(
                    "d3d12 multiview gate focus-textures other rooms: a room of another eye made and released: sets "
                    "asked=%llu epoch kept=%d errors=%d -> %s\n",
                    static_cast<unsigned long long>(mk), same ? 1 : 0, roomErr, otherOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate focus-textures other rooms control: rooms of every size counted, sets "
                    "asked=%llu -> %s\n",
                    static_cast<unsigned long long>(mkCtl), mkCtl > 0 ? "FAIL as it must" : "CHECK");
                check(otherOk && mkCtl > 0, "focus textures: rooms of another size neither make nor change the set");
                const bool keepOk = mkKeep > 0 && sameKeep && klKeep >= 1;
                std::printf(
                    "d3d12 multiview gate focus-textures kept: asked again with every texture reused (%llu asks): "
                    "epoch kept=%d, said=%d -> %s\n",
                    static_cast<unsigned long long>(mkKeep), sameKeep ? 1 : 0, klKeep, keepOk ? "PASS" : "CHECK");
                std::printf("     log: %s\n", log_last_here("every texture of set").c_str());
                std::printf("d3d12 multiview gate focus-textures kept control: no set kept, epoch kept=%d -> %s\n",
                            sameKeepCtl ? 1 : 0, !sameKeepCtl && mkKeepCtl > 0 ? "FAIL as it must" : "CHECK");
                check(keepOk && !sameKeepCtl && mkKeepCtl > 0,
                      "focus textures: a set asked for again with every texture reused keeps the one in use and its "
                      "epoch");

                // A room of the atlas removed past the guard: the set made again from kept textures only (a new
                // epoch), not past the guard (nothing new). Control: past counted with nothing new.
                auto removed = [&](uint32_t oldBits, uint64_t& pastN, bool& newEpoch) {
                    mv::frame_from(g, 3.0, 0);
                    D3D12_RESOURCE_DESC cd3 = colour->GetDesc();
                    ComPtr<ID3D12Resource> extra;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd3,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&extra));
                    mv::frame_from(g, 3.0, 0);  // (its texture made: the set made again)
                    const uint64_t e0 = mv::focus_textures_epoch(), p0 = mv::count(mv::kFocusTexturesPastGuard);
                    mv::focus_textures_old_rooms_rule(oldBits);
                    mv::vram_test(900ull << 20, 1000ull << 20);
                    extra.Reset();
                    mv::frame_from(g, 3.0, 0);
                    mv::vram_test(0, 0);
                    mv::focus_textures_old_rooms_rule(0);
                    pastN = mv::count(mv::kFocusTexturesPastGuard) - p0;
                    newEpoch = mv::focus_textures_epoch() != e0 && mv::focus_textures_epoch() != 0;
                };
                uint64_t pastRm = 0, pastCtl = 0;
                bool newE = false, newECtl = false;
                removed(0, pastRm, newE);
                removed(4, pastCtl, newECtl);
                const int pastErr = errors("focus textures: a room removed past the guard");
                const bool pastOk = newE && pastRm == 0 && !pastErr;
                std::printf(
                    "d3d12 multiview gate focus-textures removed room: set made again=%d, past the guard counted=%llu "
                    "errors=%d -> %s\n",
                    newE ? 1 : 0, static_cast<unsigned long long>(pastRm), pastErr, pastOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate focus-textures removed room control: past with nothing new, counted=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(pastCtl), pastCtl > 0 ? "FAIL as it must" : "CHECK");
                check(pastOk && pastCtl > 0,
                      "focus textures: a set made again from kept textures only isn't past the guard");
            }

            // Off again: the set let go; slice 1 at the capped size, as before the key.
            mv::set_focus_textures(false);
            mv::frame_from(g, 3.0, 0);
            record(true);
            const bool offNone = !mv::focus_texture_of(colour.Get());
            const int offWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), capped);
            const int offErr = errors("focus textures: off");
            std::printf("d3d12 multiview gate focus-textures off: set=%d capped_slice1_wrong=%d errors=%d -> %s\n",
                        offNone ? 0 : 1, offWrong, offErr, offNone && !offWrong && !offErr ? "PASS" : "CHECK");
            std::printf(
                "d3d12 multiview gate focus-textures off control: slice 1 against the asked 96x96, %d wrong -> %s\n",
                wrong_focus_pixels(read_slice(r, colour.Get(), 1), big),
                wrong_focus_pixels(read_slice(r, colour.Get(), 1), big) > 0 ? "FAIL as it must" : "CHECK");
            check(offNone && !offWrong && !offErr, "focus textures: off lets the set go, slice 1 as before");
            mv::focus_textures_settle_ms(500);
            mv::frame_from(g, 1.0, 0);
            record(true);
            ID3D12Resource* img =
                nullptr;  // (the image composed from these passes: the serial checks below start here)
            D3D12_RESOURCE_STATES ist{};
            mv::debug_image(img, ist);
        };
    uint64_t ftDoubled = 0;  // (doubled draws the gates add: the absolute counts checked later are without them)
    {
        wchar_t runs[16] = {};
        const int n = GetEnvironmentVariableW(L"SIM_QVFR_FT_RUNS", runs, 16) ? std::max(0, _wtoi(runs)) : 0;
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        for (int i = 0; i < n; ++i) focus_textures_gates();
        ftDoubled = mv::count(mv::kDoubledDraws) - d0;
    }

    // The coverage gate: no focus image until the stereo draws are covered for its frames in a row (here one).
    ID3D12Resource* image = nullptr;
    D3D12_RESOURCE_STATES imageState{};
    const uint64_t heldBefore = mv::count(mv::kFramesHeld);
    const bool held =
        !mv::debug_image(image, imageState) && !mv::focus_ready() && mv::count(mv::kFramesHeld) == heldBefore + 1;
    mv::coverage_gate(0.995, 1);
    mv::frame_from(g, 1.0, 0);  // the frame that drew it: 1 draw made twice, none waiting
    check(held && mv::focus_ready(),
          "coverage gate: held back before the frame that covered the stereo draws, on after");
    // The debug compose: our image of both focus views, tonemapped (sqrt(c / (1 + c))) from slice 1.
    bool debugOk = mv::debug_image(image, imageState) && image && image->GetDesc().Width == 2 * used.focusW &&
                   image->GetDesc().Height == used.focusH;
    int wrongDebug = -1;
    if (debugOk) {
        r.queue->Wait(r.fence.Get(), 0);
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
        r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&back));
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {image, 0, imageState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
        D3D12_TEXTURE_COPY_LOCATION src{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        uint8_t* q = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(&q));
        wrongDebug = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const float* c = &focus[(y * kAtlasW + x) * 4];  // slice 1 as read above
                const uint8_t* t = q + y * pitch + x * 4;
                auto tone = [](float v) { return std::sqrt(std::max(v, 0.0f) / (1 + std::max(v, 0.0f))); };
                wrongDebug +=
                    close_to(t[0] / 255.0, tone(c[0]), 1.5 / 255) && close_to(t[1] / 255.0, tone(c[1]), 1.5 / 255) ? 0
                                                                                                                   : 1;
            }
        back->Unmap(0, nullptr);
    }
    std::snprintf(what, sizeof(what),
                  "debug compose: the image is both focus views from slice 1, tonemapped (%d wrong pixels)",
                  wrongDebug);
    check(debugOk && wrongDebug == 0, what);
    check(imageState == D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
          "debug compose: the image rests in ALL_SHADER_RESOURCE (a compositor reads it as it is: no same-state "
          "barrier)");

