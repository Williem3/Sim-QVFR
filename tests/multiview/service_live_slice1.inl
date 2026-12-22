// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Live eyes in slice-1 mode (ace_multiview_live_slice1): ACE's split draws (the culling stages' pipeline and
// ExecuteIndirects) at a live share with the focus fitting slice 1: the eyes by the game's pipeline with the live
// constants, the focus views by the flag twin in slice 1; no focus textures made. Against the path before (the focus
// textures for the region) and the launch size.
            {
                const uint64_t psHash = mv::live_hash(ps.data(), ps.size());
                mv::LiveRule keepPs;  // (rules given: the stereo pixel shader reviewed, nothing to patch)
                keepPs.stage = mv::kLiveStagePs;
                keepPs.shader = psHash;
                keepPs.rows = 1;
                keepPs.op = mv::kLiveKeep;
                mv::live_eyes_for_tests(true);
                mv::set_focus_textures(true);
                mv::focus_textures_settle_ms(0);
                mv::live_eyes_settle(1);
                mv::set_live_constants({keepPs});
                const int logAt = log_print("d3d12 multiview: live eyes", 1 << 30);
                auto liveNow = []() {
                    const mv::LiveEyesState st = mv::live_eyes_state();
                    return st.hold == 0 && st.liveW && st.liveW < st.launchW;
                };
                // Three frames at a share in culling mode (mode, proof): the last one's picture.
                auto frames = [&](double share, uint32_t mode, uint32_t proof, const char* what) {
                    mv::set_eye_region(share, share);
                    Picture p{};
                    for (int i = 0; i < 3; ++i) p = picture(mode, proof, plain, what);
                    return p;
                };
                mv::set_live_slice1(true);
                const Picture launch = frames(1.0, 1, 2, "slice 1: the launch size");
                // The path before: the key off, the focus textures for the region (the eyes' reference at 50%).
                mv::set_live_slice1(false);
                const Picture before = frames(0.5, 1, 2, "slice 1: the key off, the focus textures");
                const bool beforeSet = mv::focus_texture_of(colour.Get()) != nullptr, beforeLive = liveNow();
                // Slice-1 mode at 50%: the same eyes, the focus views in slice 1 as the launch size's, no set.
                mv::set_live_slice1(true);
                const Picture s1 = frames(0.5, 1, 2, "slice 1: on at 50%");
                const bool s1Set = mv::focus_texture_of(colour.Get()) != nullptr, s1Live = liveNow();
                const int eyesDiff = differ(before.s0, s1.s0), focusDiff = differ(launch.s1, s1.s1);
                const bool s1Ok = beforeLive && s1Live && !s1Set && eyesDiff == 0 && focusDiff == 0 &&
                                drawn(s1.s0) > 0 && drawn(s1.s1) > 0 && s1.errors == 0;
                std::printf(
                    "d3d12 multiview gate live-slice1: 50%%, every stereo draw split: live=%d, focus textures made=%d; "
                    "eyes differ from the focus textures' path %d, slice 1 differs from the launch size's %d (drawn "
                    "%d/%d px), debug errors=%d -> %s\n",
                    s1Live ? 1 : 0, s1Set ? 1 : 0, eyesDiff, focusDiff, drawn(s1.s0), drawn(s1.s1), s1.errors,
                    s1Ok ? "PASS" : "CHECK");
                check(s1Ok, "live slice 1: the eyes live by their own call, the focus views in slice 1, no set made");
                std::printf("d3d12 multiview gate live-slice1 control: the key off, focus textures made=%d -> %s\n",
                            beforeSet ? 1 : 0, beforeSet ? "FAIL as it must" : "CHECK");
                check(beforeSet, "live slice 1: the control: the path before makes a set for the region");
                // Focus culling's buffers let go (the memory guard over its budget) and back, still live in slice 1.
                constexpr uint64_t kMB = 1ull << 20;
                mv::vram_guard_reset();
                mv::vram_restore_ms(300);
                mv::set_vram_guard(95);
                mv::vram_test(10100 * kMB, 10000 * kMB);
                // (the guard acts on its own clock: frames for 0.8 s, as the guard's own gate runs)
                auto runFor = [&](double seconds) {
                    const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
                    while (std::chrono::steady_clock::now() < by) {
                        frames(0.5, 1, 2, "slice 1: the guard's clock");
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                };
                runFor(0.8);
                const Picture shed = frames(0.5, 1, 2, "slice 1: culling shed");
                const bool shedFlag = mv::focus_cull_counts().shed, shedLive = liveNow();
                mv::vram_test(9000 * kMB, 10000 * kMB);
                runFor(0.6);
                const Picture back = frames(0.5, 1, 2, "slice 1: culling back");
                const bool backLive = liveNow();
                mv::vram_test(0, 0);
                mv::set_vram_guard(85);
                mv::vram_restore_ms(0);
                mv::vram_guard_reset();
                const int shed0 = differ(before.s0, shed.s0), shed1 = differ(launch.s1, shed.s1);
                const int back0 = differ(before.s0, back.s0), back1 = differ(launch.s1, back.s1);
                const bool shedOk = shedFlag && shedLive && backLive && shed0 == 0 && shed1 == 0 && back0 == 0 &&
                                    back1 == 0 && !mv::focus_texture_of(colour.Get());
                std::printf(
                    "d3d12 multiview gate live-slice1 culling shed: shed=%d live=%d (eyes differ %d, slice 1 %d); back: "
                    "live=%d (eyes differ %d, slice 1 %d) -> %s\n",
                    shedFlag ? 1 : 0, shedLive ? 1 : 0, shed0, shed1, backLive ? 1 : 0, back0, back1,
                    shedOk ? "PASS" : "CHECK");
                check(shedOk, "live slice 1: focus culling's buffers let go and back, the region stays right");
                // The focus past slice 1 while live (its focus textures made for its size) and back.
                picDensity = 3.0;
                const Picture big = frames(0.5, 1, 2, "slice 1: the focus past slice 1");
                const bool bigSet = mv::focus_texture_of(colour.Get()) != nullptr, bigLive = liveNow();
                picDensity = 1.0;
                const Picture backIn = frames(0.5, 1, 2, "slice 1: the focus back in slice 1");
                const Picture backIn2 = frames(0.5, 1, 2, "slice 1: the focus back in slice 1, settled");
                const bool backInSet = mv::focus_texture_of(colour.Get()) != nullptr, backInLive = liveNow();
                const int big0 = differ(before.s0, big.s0), backIn0 = differ(before.s0, backIn2.s0),
                          backIn1 = differ(launch.s1, backIn2.s1);
                const bool sizeOk = bigSet && bigLive && big0 == 0 && !backInSet && backInLive && backIn0 == 0 &&
                                    backIn1 == 0 && big.errors == 0 && backIn.errors == 0 && backIn2.errors == 0;
                std::printf(
                    "d3d12 multiview gate live-slice1 sizes: past slice 1: set=%d live=%d eyes differ %d; back: set=%d "
                    "live=%d eyes differ %d, slice 1 differs %d -> %s\n",
                    bigSet ? 1 : 0, bigLive ? 1 : 0, big0, backInSet ? 1 : 0, backInLive ? 1 : 0, backIn0, backIn1,
                    sizeOk ? "PASS" : "CHECK");
                check(sizeOk, "live slice 1: the focus size across slice 1's limit and back while live");
                std::printf(
                    "d3d12 multiview gate live-slice1 sizes control: past slice 1 the focus textures are made=%d -> "
                    "%s\n",
                    bigSet ? 1 : 0, bigSet ? "FAIL as it must" : "CHECK");
                check(bigSet, "live slice 1: the control: a focus past slice 1 takes its focus textures");
                // A draw that can't split (focus culling off: the doubled route, one call): the focus textures for
                // the region as before, said once; the picture as the path before's.
                const Picture oneCall = frames(0.5, 0, 0, "slice 1: culling off");
                const Picture oneCall2 = frames(0.5, 0, 0, "slice 1: culling off, settled");
                const bool fbSet = mv::focus_texture_of(colour.Get()) != nullptr, fbLive = liveNow();
                const bool fbSaid = !log_last_here("slice 1 can't serve the live region (stereo draws are doubled in "
                                                   "one call")
                                         .empty();
                const int fb0 = differ(before.s0, oneCall2.s0);
                const bool fbOk = fbSet && fbLive && fbSaid && fb0 == 0 && oneCall.errors == 0 && oneCall2.errors == 0;
                std::printf(
                    "d3d12 multiview gate live-slice1 fallback: a stereo draw that can't split: said=%d, focus textures "
                    "made=%d, live=%d, eyes differ from the path before %d -> %s\n",
                    fbSaid ? 1 : 0, fbSet ? 1 : 0, fbLive ? 1 : 0, fb0, fbOk ? "PASS" : "CHECK");
                check(fbOk, "live slice 1: a draw that can't split falls back to the focus textures, named");
                if (!s1Ok || !shedOk || !sizeOk || !fbOk) log_print("d3d12 multiview: live eyes", logAt);
                mv::set_live_constants({});
                mv::set_eye_region(1, 1);
                frames(1.0, 1, 2, "slice 1: the launch size again");
                mv::set_focus_textures(false);
                mv::focus_textures_settle_ms(500);
                mv::live_eyes_settle(30);
                mv::live_eyes_for_tests(false);
                picture(1, 2, plain, "slice 1: done");
            }
