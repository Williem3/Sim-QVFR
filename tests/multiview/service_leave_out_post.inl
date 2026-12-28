// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include, inside the post block of
// service_post_setup.inl ... service_dlss_per_eye_lifetimes.inl), not a file to compile on its own.
// [experiment] ace_multiview_leave_out on the post: the post draw, then the post dispatch, left out of the focus views
// by their shader's hash (the eyes bit-identical, the focus views lacking that pass), a fill in the left-out draw's
// place, the confirmation line and its counter; the key empty again gives the output as before, bit for bit.
    {
        // (a set takes effect at the next frame, and is confirmed after the first whole frame it was in force from)
        auto leave = [&](const std::string& key, const char* fill) {
            mv::set_leave_out(key.c_str(), false, fill);
            mv::frame_from(g, 1.0, 0);
            mv::frame_from(g, 1.0, 0);
        };
        using Px = std::vector<float>;
        auto pass = [&](Px& kb0, Px& kb1, Px& kc0, Px& kc1) {
            postRecord(whole, false);
            kb0 = read_slice(r, bTex.Get(), 0), kb1 = read_slice(r, bTex.Get(), 1);
            kc0 = read_slice(r, cTex.Get(), 0), kc1 = read_slice(r, cTex.Get(), 1);
            mv::frame_from(g, 1.0, 0);  // (the frame the set was in force for ends: its confirmation)
        };
        auto area_is = [&](const std::vector<float>& t, float v) {  // focus-view pixels not `v` (every channel)
            int n = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x)
                    for (int k = 0; k < 4; ++k) n += t[(y * kAtlasW + x) * 4 + k] == v ? 0 : 1;
            return n;
        };
        Px kb0, kb1, kc0, kc1, lb0, lb1, lc0, lc1, db0, db1, dc0, dc1, fb0, fb1, fc0, fc1, eb0, eb1, ec0, ec1;
        mv::set_leave_out("", false, "");
        mv::frame_from(g, 1.0, 0);
        pass(kb0, kb1, kc0, kc1);  // (the key empty: the output as without the diagnostic)
        const InForce before = leave_in_force();
        errors("leave out post: before");
        // The post draw left out: its focus views keep the clear, the dispatch after it reads that; the eyes as before.
        leave(hash_key(pps), "");
        pass(lb0, lb1, lc0, lc1);
        const InForce drawSet = leave_in_force();
        const int drawErr = errors("leave out post: the draw left out");
        const bool drawOk = lb0 == kb0 && lc0 == kc0 && area_is(lb1, -2.0f) == 0 && area_is(kb1, -2.0f) > 0 && lc1 != kc1 &&
                            drawSet.set == std::max(before.set, 0) + 1 && drawSet.draws == 1 &&
                            drawSet.dispatches == 0 &&
                            drawSet.line.find("1 of 1 named pipelines used") != std::string::npos && drawErr == 0;
        std::printf(
            "d3d12 multiview gate leave out post draw: eyes same=%d dispatch eyes same=%d focus left as cleared "
            "(not -2: %d), set %d after %d, left out %lld draws %lld dispatches, errors=%d -> %s\n",
            lb0 == kb0, lc0 == kc0, area_is(lb1, -2.0f), drawSet.set, before.set, drawSet.draws, drawSet.dispatches,
            drawErr, drawOk ? "PASS" : "CHECK");
        if (!drawOk) std::printf("     log: %s\n", drawSet.line.c_str());
        // The post dispatch left out: its focus views keep C's clear; the draw before it as without the key.
        leave(hash_key(pcs), "");
        pass(db0, db1, dc0, dc1);
        const InForce dispSet = leave_in_force();
        const int dispErr = errors("leave out post: the dispatch left out");
        const bool dispOk = db0 == kb0 && db1 == kb1 && dc0 == kc0 && area_is(dc1, -3.0f) == 0 &&
                            dispSet.set == drawSet.set + 1 && dispSet.draws == 0 && dispSet.dispatches == 1 &&
                            dispErr == 0;
        std::printf(
            "d3d12 multiview gate leave out post dispatch: eyes same=%d draw same=%d focus left as cleared (not -3: "
            "%d), left out %lld draws %lld dispatches, errors=%d -> %s\n",
            db0 == kb0, db1 == kb1, area_is(dc1, -3.0f), dispSet.draws, dispSet.dispatches, dispErr,
            dispOk ? "PASS" : "CHECK");
        if (!dispOk) std::printf("     log: %s\n", dispSet.line.c_str());
        // A compute pipeline made at a released graphics pipeline's address (the heap reuses them) is named by its cs,
        // not by the old pipeline's shaders: the graphics record put at csPso2's address, then the compute route's
        // notes made as its creation makes them. Control: without that route the old record names it, nothing left out.
        {
            Px sb0, sb1, sc0, sc1, ub0, ub1, uc0, uc1;
            leave("", "");  // (each set below its own: its own in-force line)
            mv::leave_out_graphics_at_for_tests(csPso2.Get(), fp);
            leave(hash_key(pcs), "");
            pass(sb0, sb1, sc0, sc1);
            const InForce staleSet = leave_in_force();
            const int staleErr = errors("leave out post: a graphics record at the dispatch's address");
            mv::compute_made_for_tests(csPso2.Get(), {pcs.data(), pcs.size()});
            leave("", "");
            leave(hash_key(pcs), "");
            pass(ub0, ub1, uc0, uc1);
            const InForce reuseSet = leave_in_force();
            const int reuseErr = errors("leave out post: a compute pipeline made at a graphics one's address");
            const bool reuseOk = ub0 == kb0 && ub1 == kb1 && uc0 == kc0 && area_is(uc1, -3.0f) == 0 &&
                                 reuseSet.draws == 0 && reuseSet.dispatches == 1 && reuseErr == 0;
            std::printf(
                "d3d12 multiview gate leave out post dispatch at a reused address: eyes same=%d draw same=%d focus left "
                "as cleared (not -3: %d), left out %lld draws %lld dispatches, errors=%d -> %s\n",
                ub0 == kb0, ub1 == kb1, area_is(uc1, -3.0f), reuseSet.draws, reuseSet.dispatches, reuseErr,
                reuseOk ? "PASS" : "CHECK");
            if (!reuseOk) std::printf("     log: %s\n", reuseSet.line.c_str());
            const bool staleFails = staleSet.dispatches == 0 && area_is(sc1, -3.0f) > 0 && staleErr == 0;
            std::printf(
                "d3d12 multiview gate leave out post dispatch at a reused address control: the old graphics record "
                "kept, left out %lld dispatches, focus not left as cleared (not -3: %d) -> %s\n",
                staleSet.dispatches, area_is(sc1, -3.0f), staleFails ? "FAIL as it must" : "CHECK");
            if (!staleFails) std::printf("     log: %s\n", staleSet.line.c_str());
            check(reuseOk && staleFails,
                  "leave out: a compute pipeline made at a released graphics pipeline's address named by its cs");
        }
        // The fill: the left-out draw's focus view cleared white instead (its target bound, in the render-target
        // state); the eyes as before; the debug layer finds nothing in the list around it.
        leave(hash_key(pps), "white");
        pass(fb0, fb1, fc0, fc1);
        const int fillErr = errors("leave out post: the fill");
        const bool fillOk = fb0 == kb0 && fc0 == kc0 && area_is(fb1, 1.0f) == 0 && fillErr == 0 &&
                            leave_in_force().line.find("fills 1 made, 0 not possible") != std::string::npos;
        std::printf("d3d12 multiview gate leave out post fill: eyes same=%d focus white (not: %d), errors=%d -> %s\n",
                    fb0 == kb0, area_is(fb1, 1.0f), fillErr, fillOk ? "PASS" : "CHECK");
        // The key empty again: everything as before, bit for bit (the state the left-out passes left is the state
        // without them). Control: the left-out draw's focus views differ from it.
        leave("", "");
        pass(eb0, eb1, ec0, ec1);
        const InForce none = leave_in_force();
        const bool emptyOk = eb0 == kb0 && eb1 == kb1 && ec0 == kc0 && ec1 == kc1 &&
                             none.line.find("(none)") != std::string::npos && none.draws == 0 &&
                             errors("leave out post: empty again") == 0;
        std::printf("d3d12 multiview gate leave out post empty: output same=%d, set %d (none) -> %s\n",
                    eb0 == kb0 && eb1 == kb1 && ec0 == kc0 && ec1 == kc1, none.set, emptyOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate leave out post control: the left-out draw's focus views same as without=%d -> %s\n",
                    lb1 == kb1, lb1 != kb1 ? "FAIL as it must" : "CHECK");
        check(drawOk && dispOk && fillOk && emptyOk && lb1 != kb1,
              "leave out: a post draw and a post dispatch left out of the focus views by hash, the eyes bit-identical, "
              "a fill in the draw's place, the key empty again as before");
    }
