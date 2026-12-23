// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include), not a file to compile on
// its own. Focus quality below DLAA, its MSAA gate, the gating and hold, and the start of focus textures with the final
// pass as ACE's tonemap.
                        // ---- Focus quality: below DLAA the game list's final pass isn't drawn again (its image is
                        // never published). The same images as with it drawn, one final pass fewer a frame. Control:
                        // the deferred redraw's capture skipped too: no new image.
                        {
                            mv::focus_upscale_game_final_for_tests(true);  // (as before: drawn again, held)
                            for (int i = 0; i < 2; ++i) frameUp(0.5f);
                            (void)imgNow();  // (debug_serial: the copies up to the image last asked for)
                            const uint64_t drawsKept0 = mv::count(mv::kPostDraws), serialKept0 = mv::debug_serial();
                            for (int i = 0; i < 4; ++i) frameUp(0.5f);
                            const Img keptImg = imgNow();
                            const uint64_t drawsKept = mv::count(mv::kPostDraws) - drawsKept0,
                                           serialsKept = mv::debug_serial() - serialKept0;
                            mv::focus_upscale_game_final_for_tests(false);
                            for (int i = 0; i < 2; ++i) frameUp(0.5f);
                            (void)imgNow();
                            const uint64_t upDraws0 = mv::count(mv::kPostDraws),
                                           skip0 = mv::focus_upscale_final_skipped(), upSerial0 = mv::debug_serial();
                            for (int i = 0; i < 4; ++i) frameUp(0.5f);
                            const Img skipped = imgNow();
                            const uint64_t draws = mv::count(mv::kPostDraws) - upDraws0,
                                           skips = mv::focus_upscale_final_skipped() - skip0,
                                           serials = mv::debug_serial() - upSerial0;
                            const int skippedWrong = patWrong(skipped), skippedApart = apart(skipped, keptImg);
                            const std::string skipLine =
                                log_last("focus upscale: the game list's final pass not drawn");
                            const int skipErr = errors("focus quality final skipped");
                            mv::focus_upscale_capture_skip_for_tests(true);  // (control)
                            (void)imgNow();
                            const uint64_t serialC0 = mv::debug_serial();
                            const uint64_t heldCap0 = mv::focus_upscale_held(mv::kUpHoldCapture),
                                           heldEyes0 = mv::focus_upscale_held(mv::kUpHoldEye0) +
                                                       mv::focus_upscale_held(mv::kUpHoldEye1);
                            for (int i = 0; i < 3; ++i) frameUp(0.5f);
                            (void)imgNow();
                            const uint64_t serialsCtl = mv::debug_serial() - serialC0;
                            const uint64_t heldCap = mv::focus_upscale_held(mv::kUpHoldCapture) - heldCap0,
                                           heldEyes = mv::focus_upscale_held(mv::kUpHoldEye0) +
                                                      mv::focus_upscale_held(mv::kUpHoldEye1) - heldEyes0;
                            const std::string capLine = log_last("focus aa: the final pass not deferred");
                            mv::focus_upscale_capture_skip_for_tests(false);
                            for (int i = 0; i < 3; ++i) frameUp(0.5f);
                            (void)errors("focus quality final skipped control");
                            const bool skipOk = skippedWrong == 0 && skippedApart == 0 && skipped.w == 128 &&
                                                drawsKept == draws + 4 && skips == 4 && serials == serialsKept &&
                                                serials > 0 && !skipLine.empty() && skipErr == 0;
                            std::printf(
                                "d3d12 multiview gate focus quality final skipped: 4 frames at 50%%: the game list's "
                                "redraw kept: post draws %llu, images %llu; skipped: post draws %llu, skipped %llu, "
                                "images %llu, image %ux%u pattern_wrong=%d apart_from_kept=%d; errors=%d -> %s\n",
                                static_cast<unsigned long long>(drawsKept),
                                static_cast<unsigned long long>(serialsKept), static_cast<unsigned long long>(draws),
                                static_cast<unsigned long long>(skips), static_cast<unsigned long long>(serials),
                                skipped.w, skipped.h, skippedWrong, skippedApart, skipErr,
                                skipOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf("     log: %s\n", skipLine.c_str());
                            std::printf(
                                "d3d12 multiview gate focus quality final skipped control: the capture skipped too, "
                                "images %llu in 3 frames -> %s\n",
                                static_cast<unsigned long long>(serialsCtl),
                                serialsCtl == 0 ? "FAIL as it must" : "CHECK (an image without the capture)");
                            check(skipOk && serialsCtl == 0,
                                  "focus quality: below DLAA the game list's final pass isn't drawn again, the same "
                                  "images published; without the deferred redraw's capture none would be");
                            // Those 3 frames without an image are counted as holds, by why, and the refusal's line
                            // says the image is held (not that the game list's redraw stands). Control: the eyes'
                            // holds alone (what the per-second line counted before) see none of them.
                            const bool capOk =
                                heldCap == 3 && capLine.find("the last image held") != std::string::npos;
                            std::printf(
                                "d3d12 multiview gate focus quality holds counted: 3 frames without the capture: %llu "
                                "held as \"the final pass not captured\", the line says the image held=%d -> %s\n",
                                static_cast<unsigned long long>(heldCap),
                                capLine.find("the last image held") != std::string::npos ? 1 : 0,
                                capOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf("     log: %s\n", capLine.c_str());
                            std::printf(
                                "d3d12 multiview gate focus quality holds counted control: the eyes' holds alone: "
                                "%llu -> %s\n",
                                static_cast<unsigned long long>(heldEyes),
                                heldEyes == 0 ? "FAIL as it must" : "CHECK (the eyes' counts saw them)");
                            check(capOk && heldEyes == 0,
                                  "focus quality: a frame below DLAA without our deferred redraw is counted as a hold "
                                  "with its why, its line true");
                        }
                        // ---- Focus quality's MSAA gate: a 4x room of the atlas's size alive at 50%: the focus views
                        // drawn at the full size (64), the reason said, the image still coming; the room released:
                        // below DLAA again. Control: the MSAA check left out (the share drawn with MSAA rooms).
                        {
                            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{colour->GetDesc().Format, 4};
                            const bool msOffered = SUCCEEDED(r.device->CheckFeatureSupport(
                                                       D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) &&
                                                   q.NumQualityLevels > 0;
                            if (!msOffered) {
                                std::puts(
                                    "note 4x MSAA of the scene colour's format not offered here: the focus "
                                    "quality MSAA gate skipped");
                            } else {
                                (void)errors("focus quality msaa before");
                                D3D12_RESOURCE_DESC msDesc = colour->GetDesc();
                                msDesc.SampleDesc = {4, 0};
                                msDesc.MipLevels = 1;
                                msDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                                ComPtr<ID3D12Resource> msRoom;
                                const uint64_t rooms0 = mv::count(mv::kRoomTextures);
                                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &msDesc,
                                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                                  IID_PPV_ARGS(&msRoom));
                                const bool isRoom = msRoom && mv::count(mv::kRoomTextures) > rooms0;
                                mv::focus_upscale_msaa_check_off_for_tests(true);  // (control first)
                                for (int i = 0; i < 2; ++i) frameUp(0.5f);
                                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                                for (int i = 0; i < 3; ++i) frameUp(0.5f);
                                mv::Geometry msCtl;
                                mv::geometry_latest(msCtl);
                                mv::focus_upscale_msaa_check_off_for_tests(false);
                                (void)errors("focus quality msaa control");
                                for (int i = 0; i < 2; ++i) frameUp(0.5f);
                                (void)imgNow();
                                const uint64_t msSerial0 = mv::debug_serial();
                                for (int i = 0; i < 4; ++i) frameUp(0.5f);
                                const Img msImg = imgNow();
                                const uint64_t msSerials = mv::debug_serial() - msSerial0;
                                mv::Geometry msNow;
                                mv::geometry_latest(msNow);
                                const mv::UpscaleState msState = mv::focus_upscale_state();
                                const std::string msLine = log_last("focus upscale: off: multisampled rooms");
                                const int msWrong = patWrong(msImg);
                                const int msErr = errors("focus quality msaa");
                                // (an asked size past the eye's, 96 a view: capped to the eye's 64, the cap and the
                                // MSAA in the core's state for the headset menu; then back to 64)
                                g.renderScale = 1.0f;
                                record(true);
                                velocityPass();
                                if (afterVelocity) afterVelocity();
                                finalUp();
                                // (the cap stands only with multisampled focus textures off: the rule before)
                                mv::set_focus_textures_msaa(false);
                                mv::frame_from(g, 3.0, 0);
                                const mv::UpscaleState capState = mv::focus_upscale_state();
                                const std::string capLine = log_last("focus cap: on:");
                                for (int i = 0; i < 2; ++i) frameUp(0.5f);
                                // (with them on, the default: the set made at 96 a view for the 4x room, no cap)
                                mv::set_focus_textures_msaa(true);
                                mv::frame_from(g, 3.0, 0);
                                const mv::UpscaleState liftState = mv::focus_upscale_state();
                                const bool lifted = !liftState.capped && mv::focus_texture_of(msRoom.Get()) &&
                                                    mv::focus_texture_of(msRoom.Get())->GetDesc().SampleDesc.Count == 4;
                                std::printf(
                                    "d3d12 multiview gate focus quality msaa cap lifted: asked 96 with a 4x room: "
                                    "capped %d, its focus texture 4x=%d -> %s\n",
                                    liftState.capped ? 1 : 0, lifted ? 1 : 0, lifted ? "PASS" : "CHECK");
                                check(lifted, "focus quality: multisampled focus textures lift the cap under MSAA");
                                for (int i = 0; i < 2; ++i) frameUp(0.5f);
                                const bool capOk = msState.msaa && capState.msaa && capState.capped &&
                                                   capState.askedW == 96 && capState.drawnW == 64 && !capLine.empty();
                                msRoom.Reset();  // (released: the room dropped)
                                for (int i = 0; i < 3; ++i) frameUp(0.5f);
                                std::this_thread::sleep_for(std::chrono::milliseconds(1100));
                                for (int i = 0; i < 4; ++i) frameUp(0.5f);
                                mv::Geometry single;
                                mv::geometry_latest(single);
                                const Img singleImg = imgNow();
                                const int singleWrong = patWrong(singleImg);
                                const mv::UpscaleState singleState = mv::focus_upscale_state();
                                const int singleErr = errors("focus quality msaa released");
                                const bool msOk = isRoom && msNow.focusW == 64 && msNow.outW == 64 &&
                                                  msNow.renderScale == 1.0f && msState.off == mv::UpscaleOff::kMsaa &&
                                                  msState.asked == 0.5f && !msLine.empty() && msSerials > 0 &&
                                                  msWrong == 0 && msErr == 0 && single.focusW == 32 &&
                                                  single.outW == 64 && singleState.off == mv::UpscaleOff::kNone &&
                                                  singleWrong == 0 && singleErr == 0 && capOk &&
                                                  !singleState.msaa && !singleState.capped;
                                std::printf(
                                    "d3d12 multiview gate focus quality msaa: a 4x room alive (room=%d) at 50%%: drawn "
                                    "%u (out %u) scale %.2f, state off=%d asked %.2f, images %llu pattern_wrong=%d; "
                                    "released: drawn %u (out %u) state off=%d pattern_wrong=%d; errors=%d/%d -> %s\n",
                                    isRoom ? 1 : 0, msNow.focusW, msNow.outW, msNow.renderScale,
                                    static_cast<int>(msState.off), msState.asked,
                                    static_cast<unsigned long long>(msSerials), msWrong, single.focusW, single.outW,
                                    static_cast<int>(singleState.off), singleWrong, msErr, singleErr,
                                    msOk ? "PASS" : "CHECK (see the numbers)");
                                std::printf("     log: %s\n", msLine.c_str());
                                std::printf(
                                    "     the core's menu state: msaa %d; asked 96: capped %d msaa %d asked %u drawn %u; "
                                    "released: msaa %d capped %d\n     log: %s\n",
                                    msState.msaa ? 1 : 0, capState.capped ? 1 : 0, capState.msaa ? 1 : 0,
                                    capState.askedW, capState.drawnW, singleState.msaa ? 1 : 0,
                                    singleState.capped ? 1 : 0, capLine.c_str());
                                std::printf(
                                    "d3d12 multiview gate focus quality msaa control: the MSAA check left out, a 4x "
                                    "room alive: drawn %u (out %u) -> %s\n",
                                    msCtl.focusW, msCtl.outW,
                                    msCtl.focusW == 32 ? "FAIL as it must" : "CHECK (the full size without the check)");
                                check(msOk && msCtl.focusW == 32,
                                      "focus quality: with multisampled rooms a share below 1 draws the full size, "
                                      "the reason said and the image coming; single-sampled again, below DLAA");
                            }
                        }
                        // ---- Focus quality (step 3, gating and hold): below DLAA only our deferred list publishes, with
                        // both eyes upscaled. One eye declined: the image's serial unchanged (held), then back. The
                        // trigger lost for over a second and 30 frames: DLAA (drawn at 64), and below it again a second
                        // after it is back. Control: the game's list publishing below DLAA too.
                        for (int i = 0; i < 2; ++i) frameUp(0.5f);
                        (void)imgNow();
                        const uint64_t serialUp0 = mv::debug_serial();
                        pat.declineEye1 = true;
                        for (int i = 0; i < 3; ++i) frameUp(0.5f);
                        const Img declined = imgNow();
                        const uint64_t serialHeld = mv::debug_serial();
                        const std::string heldLine = log_last("focus upscale: last second");
                        mv::focus_upscale_game_publish_for_tests(true);  // (control, with the old hold rule)
                        mv::focus_upscale_hold_rules_for_tests(true, false, false);
                        for (int i = 0; i < 3; ++i) frameUp(0.5f);
                        (void)imgNow();
                        const uint64_t serialCtl = mv::debug_serial();
                        mv::focus_upscale_game_publish_for_tests(false);
                        mv::focus_upscale_hold_rules_for_tests(false, false, false);
                        pat.declineEye1 = false;
                        for (int i = 0; i < 3; ++i) frameUp(0.5f);
                        const Img back = imgNow();
                        const uint64_t serialBack = mv::debug_serial();
                        const int declinedWrong = patWrong(declined), backWrong = patWrong(back);
                        // ---- The hold's limit: an eye declined 6 lists: 3 held, then the current frame's own views
                        // published (the final pass reading the scene copy in place of our output texture: the
                        // output test's control image `ctl`), at the output's size; back once both eyes are upscaled
                        // 15 lists running. Control: the old rule (held until both eyes): no image in 6 lists.
                        {
                            for (int i = 0; i < 2; ++i) frameUp(0.5f);
                            (void)imgNow();
                            const uint64_t lim0 = mv::debug_serial(), cur0 = mv::focus_upscale_current_images();
                            pat.declineEye1 = true;
                            for (int i = 0; i < 3; ++i) frameUp(0.5f);
                            (void)imgNow();
                            const uint64_t limHeld = mv::debug_serial();
                            for (int i = 0; i < 3; ++i) frameUp(0.5f);
                            const Img cur = imgNow();
                            const uint64_t limCur = mv::debug_serial(),
                                           curN = mv::focus_upscale_current_images() - cur0;
                            const std::string lookLine = log_last("an eye not upscaled 4 lists running");
                            pat.declineEye1 = false;
                            for (int i = 0; i < 14; ++i) frameUp(0.5f);
                            const Img still = imgNow();
                            for (int i = 0; i < 3; ++i) frameUp(0.5f);
                            const Img limBack = imgNow();
                            const std::string backLine = log_last("focus AA's output published again");
                            const int limErr = errors("focus quality hold limit");
                            const int curApart = apart(cur, ctl), stillApart = apart(still, ctl),
                                      limBackWrong = patWrong(limBack);
                            mv::focus_upscale_hold_rules_for_tests(true, false, false);  // (control)
                            for (int i = 0; i < 2; ++i) frameUp(0.5f);
                            (void)imgNow();
                            const uint64_t ctl0 = mv::debug_serial();
                            pat.declineEye1 = true;
                            for (int i = 0; i < 6; ++i) frameUp(0.5f);
                            (void)imgNow();
                            const uint64_t ctl6 = mv::debug_serial();
                            pat.declineEye1 = false;
                            for (int i = 0; i < 2; ++i) frameUp(0.5f);
                            mv::focus_upscale_hold_rules_for_tests(false, false, false);
                            const bool limOk = limHeld == lim0 && limCur > limHeld && curN >= 3 && curApart == 0 &&
                                               cur.w == 128 && stillApart == 0 && limBackWrong == 0 && limErr == 0 &&
                                               !lookLine.empty() && !backLine.empty();
                            std::printf(
                                "d3d12 multiview gate focus quality hold limit: an eye declined: 3 lists serial %llu "
                                "-> %llu (held); 3 more: serial %llu, %llu current frame image(s) %ux%u apart from the "
                                "scene copy's %d; back 14 lists: still the current frame's (apart %d), 17: "
                                "pattern_wrong=%d; errors=%d -> %s\n",
                                static_cast<unsigned long long>(lim0), static_cast<unsigned long long>(limHeld),
                                static_cast<unsigned long long>(limCur), static_cast<unsigned long long>(curN), cur.w,
                                cur.h, curApart, stillApart, limBackWrong, limErr,
                                limOk ? "PASS" : "CHECK (see the numbers)");
                            std::printf("     log: %s\n     log: %s\n", lookLine.c_str(), backLine.c_str());
                            std::printf(
                                "d3d12 multiview gate focus quality hold limit control: the old rule, an eye declined "
                                "6 lists: serial %llu -> %llu -> %s\n",
                                static_cast<unsigned long long>(ctl0), static_cast<unsigned long long>(ctl6),
                                ctl6 == ctl0 ? "FAIL as it must" : "CHECK (published without the rule)");
                            check(limOk && ctl6 == ctl0,
                                  "focus quality: a hold lasts 3 lists, then the current frame's own views at the "
                                  "output's size; back after 15 lists with both eyes");
                        }
                        mv::Geometry belowNow;
                        mv::geometry_latest(belowNow);
                        upArm = false;  // the trigger lost: 31 frames, a second, the gate's drop, 20 more frames
                        // (the focus textures' settle time held long until the drop is seen: the frame the gate drops
                        // still draws with the set made below DLAA; then 400 ms, the full size's made. Waited on the
                        // gate's state, not a time: in a slow run the 31 frames alone took over a second, the drop
                        // came among them and the full size's set was made before the frame looked at)
                        mv::focus_textures_settle_ms(600000);
                        for (int i = 0; i < 31; ++i) frameUp(0.5f);
                        int dropWaitMs = 0;
                        while (mv::focus_upscale_state().off != mv::UpscaleOff::kNoFocusAa && dropWaitMs < 20000) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                            dropWaitMs += 50;
                            frameUp(0.5f);
                        }
                        mv::Geometry dropped;
                        mv::geometry_latest(dropped);
                        const mv::UpscaleState droppedState = mv::focus_upscale_state();
                        const std::string droppedLine = log_last("focus upscale: off: focus AA hasn't run");
                        std::printf("     focus quality dropped: the gate's drop seen %d ms after the 31 frames\n",
                                    dropWaitMs);
                        mv::focus_textures_settle_ms(400);
                        std::this_thread::sleep_for(std::chrono::milliseconds(450));
                        for (int i = 0; i < 20; ++i) frameUp(0.5f);
                        mv::focus_textures_settle_ms(0);
                        mv::Geometry lost;
                        mv::geometry_latest(lost);
                        const std::string lostLine = log_last("focus upscale: gate: DLAA: focus AA hasn't run");
                        upArm = true;
                        for (int i = 0; i < 3; ++i) frameUp(0.5f);
                        mv::Geometry backSoon;
                        mv::geometry_latest(backSoon);
                        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
                        for (int i = 0; i < 4; ++i) frameUp(0.5f);
                        mv::Geometry backBelow;
                        mv::geometry_latest(backBelow);
                        const Img again = imgNow();
                        const int againWrong = patWrong(again);
                        const std::string onLine = log_last("focus upscale: gate: below DLAA");
                        const int gateErr = errors("focus quality gating");
                        const bool declineOk =
                            serialHeld == serialUp0 && declinedWrong == 0 && serialBack > serialHeld && backWrong == 0;
                        const bool lostOk = belowNow.focusW == 32 && lost.focusW == 64 && lost.outW == 64 &&
                                            !lostLine.empty() && backSoon.focusW == 64 && backBelow.focusW == 32 &&
                                            backBelow.outW == 64 && againWrong == 0 && settling.focusW == 64;
                        std::printf(
                            "d3d12 multiview gate focus quality hold: an eye declined: serial %llu -> %llu held, "
                            "image pattern_wrong=%d; back: serial %llu pattern_wrong=%d -> %s\n",
                            static_cast<unsigned long long>(serialUp0), static_cast<unsigned long long>(serialHeld),
                            declinedWrong, static_cast<unsigned long long>(serialBack), backWrong,
                            declineOk && gateErr == 0 ? "PASS" : "CHECK (see the numbers)");
                        std::printf("     log: %s\n", heldLine.c_str());
                        std::printf(
                            "d3d12 multiview gate focus quality trigger: settling drawn %u; below %u (out %u); the "
                            "trigger lost a second and 52 frames: drawn %u (out %u); back 3 frames: %u, a second on: "
                            "%u (out %u) pattern_wrong=%d; errors=%d -> %s\n",
                            settling.focusW, belowNow.focusW, belowNow.outW, lost.focusW, lost.outW, backSoon.focusW,
                            backBelow.focusW, backBelow.outW, againWrong, gateErr,
                            lostOk && gateErr == 0 ? "PASS" : "CHECK (see the numbers)");
                        std::printf("     log: %s\n     log: %s\n", lostLine.c_str(), onLine.c_str());
                        std::printf(
                            "d3d12 multiview gate focus quality hold control: the game's list publishing below DLAA, "
                            "an eye declined: serial %llu -> %llu -> %s\n",
                            static_cast<unsigned long long>(serialHeld), static_cast<unsigned long long>(serialCtl),
                            serialCtl > serialHeld ? "FAIL as it must" : "CHECK (held without the rule)");
                        // The gate dropped, the set drawn below DLAA still in use: drawn 32 of 64, never said to run
                        // below (the menu's reason the gate's, the line "off" naming the set in use). Control: the old
                        // rule (below whenever the set in use is).
                        const bool droppedOk = dropped.focusW == 32 && dropped.outW == 64 &&
                                               droppedState.off == mv::UpscaleOff::kNoFocusAa &&
                                               droppedLine.find("the set in use still drawn") != std::string::npos;
                        const bool oldSaysBelow = dropped.focusW != dropped.outW;
                        std::printf(
                            "d3d12 multiview gate focus quality dropped: the gate dropped, its set still in use: "
                            "drawn %u (out %u), state off=%d (%d: no focus AA) -> %s\n",
                            dropped.focusW, dropped.outW, static_cast<int>(droppedState.off),
                            static_cast<int>(mv::UpscaleOff::kNoFocusAa), droppedOk ? "PASS" : "CHECK");
                        std::printf("     log: %s\n", droppedLine.c_str());
                        std::printf(
                            "d3d12 multiview gate focus quality dropped control: the old rule (below while the set is) "
                            "says below=%d -> %s\n",
                            oldSaysBelow ? 1 : 0, oldSaysBelow ? "FAIL as it must" : "CHECK");
                        check(droppedOk && oldSaysBelow,
                              "focus quality: the gate dropped with the set below DLAA still in use: never said to run "
                              "below");
                        check(declineOk && lostOk && gateErr == 0 && serialCtl > serialHeld,
                              "focus quality: below DLAA only our deferred list publishes, both eyes upscaled, else "
                              "the image held; no trigger for over a second: DLAA, below it again a second after");
                        // ---- Our deferred list doesn't close, every frame: its focus AA never ran, the gate drops to
                        // DLAA after a second and 30 frames. Control: the run stored as it records (the old rule):
                        // the gate stays below DLAA with nothing submitted.
                        {
                            const auto failing = [&](bool ranAtRecord) {
                                mv::focus_aa_close_fail_for_tests(true, ranAtRecord);
                                for (int i = 0; i < 31; ++i) frameUp(0.5f);
                                std::this_thread::sleep_for(std::chrono::milliseconds(1100));
                                for (int i = 0; i < 2; ++i) frameUp(0.5f);
                                const mv::UpscaleState st = mv::focus_upscale_state();
                                mv::focus_aa_close_fail_for_tests(false, false);
                                return st;
                            };
                            const mv::UpscaleState ctlSt = failing(true);
                            const mv::UpscaleState newSt = failing(false);
                            const std::string notClosed = log_last("our list didn't close: its focus AA not counted");
                            const bool clOk = newSt.off == mv::UpscaleOff::kNoFocusAa && !notClosed.empty();
                            std::printf(
                                "d3d12 multiview gate focus quality not closed: our list failing to close 33 frames "
                                "and a second: off=%d (%d: no focus AA) -> %s\n",
                                static_cast<int>(newSt.off), static_cast<int>(mv::UpscaleOff::kNoFocusAa),
                                clOk ? "PASS" : "CHECK");
                            std::printf("     log: %s\n", notClosed.c_str());
                            std::printf(
                                "d3d12 multiview gate focus quality not closed control: stored as it records: off=%d "
                                "(%d: below DLAA) -> %s\n",
                                static_cast<int>(ctlSt.off), static_cast<int>(mv::UpscaleOff::kNone),
                                ctlSt.off == mv::UpscaleOff::kNone ? "FAIL as it must" : "CHECK");
                            check(clOk && ctlSt.off == mv::UpscaleOff::kNone,
                                  "focus quality: an eye's focus AA counts as run once our list is submitted");
                        }
                        g.renderScale = 1.0f;
                        mv::set_focus_textures(false);
                        frameAce(true);
                        mv::focus_upscale_said_reset_for_tests();
                    }
                    mv::set_focus_upscaler(nullptr, nullptr);
                    mv::set_focus_aa_for_tests(false, 0);
                    mv::set_stages(mv::kStagePost, false);
                    check(fixtureOk,
                          "focus aa (ACE's frame, the chain off): the AA reaches the image the final pass reads, from "
                          "S's colour (not a later writer's), its vectors the camera move in focus pixels (sign and "
                          "size), its jitter the told one, its exposure the game's, both eyes every frame, 0 debug "
                          "errors");
                }
                // ---- Focus textures: the final pass as ACE's tonemap (a full-screen triangle, TEXCOORD0 0..1 over the
                // viewport; the scene colour at TEXCOORD0, a non-colour room at TEXCOORD0, the veil at TEXCOORD0 and
                // a 1x1 exposure by Load) drawn over the whole focus texture at 1.5x and 2x the eye. Its focus image
                // compared with the pass computed at that size from the focus textures. Control: the atlas's viewport
                // over the focus texture. Then a pixel shader reading SV_Position: refused, slice 1 capped, one line.
                // Then live size changes across the "fits" boundary: no frame black, of a stale size or unprocessed.
                {
                    constexpr char kAceVs[] = R"(
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.p = float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.uv = p;
    return o;
})";
                    constexpr char kAcePs[] = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> V : register(t1);
Texture2D<float4> M : register(t2);
Texture2D<float4> E : register(t3);
SamplerState lin : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 a = A.SampleLevel(lin, uv, 0);
    float4 v = V.SampleLevel(lin, uv, 0);
    float m = M.SampleLevel(lin, uv, 0).x;
    return float4(a.x, m, v.x, E.Load(int3(0, 0, 0)).x);
})";
                    mv::set_focus_textures(true);  // (before the pipelines: their pixel shaders kept for the guard)
                    mv::focus_textures_settle_ms(0);
                    mv::set_stages(mv::kStagePost, false);
                    mv::set_post_chain(false);
                    const auto avs = dxil::compile_hlsl(kAceVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
                    const auto aps = dxil::compile_hlsl(kAcePs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                    D3D12_DESCRIPTOR_RANGE ar{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
                    D3D12_ROOT_PARAMETER ap{};
                    ap.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                    ap.DescriptorTable = {1, &ar};
                    D3D12_STATIC_SAMPLER_DESC asmp{};
                    asmp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                    asmp.AddressU = asmp.AddressV = asmp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    asmp.MaxLOD = D3D12_FLOAT32_MAX;
                    asmp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    const auto aBlob = serialize({1, &ap, 1, &asmp, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                    ComPtr<ID3D12RootSignature> aRoot;
                    r.device->CreateRootSignature(0, aBlob.data(), aBlob.size(), IID_PPV_ARGS(&aRoot));
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC apd = tp;
                    apd.pRootSignature = aRoot.Get();
                    apd.VS = {avs.data(), avs.size()};
                    apd.PS = {aps.data(), aps.size()};
                    ComPtr<ID3D12PipelineState> acePso, posPso;
                    r.device->CreateGraphicsPipelineState(&apd, IID_PPV_ARGS(&acePso));
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC ppd = tp;  // (kPostPs: reads A at SV_Position)
                    r.device->CreateGraphicsPipelineState(&ppd, IID_PPV_ARGS(&posPso));
                    {  // The guard's kept pixel shaders: let go with their pipeline; read ones keep only the answer.
                        size_t kn0 = 0, ka0 = 0, kn1 = 0, ka1 = 0, kn2 = 0, ka2 = 0;
                        uint64_t kb0 = 0, kb1 = 0, kb2 = 0;
                        mv::focus_textures_kept(kn0, kb0, ka0);
                        ComPtr<ID3D12PipelineState> brief;
                        r.device->CreateGraphicsPipelineState(&apd, IID_PPV_ARGS(&brief));
                        mv::focus_textures_kept(kn1, kb1, ka1);
                        brief.Reset();
                        mv::focus_textures_kept(kn2, kb2, ka2);
                        const bool keptOk = kn1 == kn0 + 1 && kb1 > kb0 && kn2 == kn0 && kb2 == kb0;
                        std::printf(
                            "d3d12 multiview gate focus-textures kept shaders: %zu kept (%llu bytes) -> one more %zu "
                            "(%llu) -> released %zu (%llu) -> %s\n",
                            kn0, static_cast<unsigned long long>(kb0), kn1, static_cast<unsigned long long>(kb1), kn2,
                            static_cast<unsigned long long>(kb2), keptOk ? "PASS" : "CHECK (see the numbers)");
                        check(keptOk, "focus textures: a kept pixel shader goes with its pipeline");
                    }
