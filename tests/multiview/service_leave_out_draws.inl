// Part of service_checks() (tests/multiview/service.cpp), read into its body there (#include, inside the per-eye block
// of service_dlss_per_eye_lifetimes.inl), not a file to compile on its own.
// [experiment] ace_multiview_leave_out on scene draws: a doubled stereo draw and a per-eye redraw left out of the
// focus views (the eyes bit-identical, the focus views as cleared), the per-eye redraw filled, the frozen list and a
// number of it, the dump of one pipeline (kept, described); the key empty again as before, bit for bit.
    {
        auto leave = [&](const std::string& key, bool dump, const char* fill) {
            mv::set_leave_out(key.c_str(), dump, fill);
            mv::frame_from(g, 1.0, 0);
            mv::frame_from(g, 1.0, 0);
        };
        const UINT fw = 2 * used.focusW, fh = used.focusH;
        auto focus_not = [&](const std::vector<float>& t, float v) {  // focus-view pixels not `v` (every channel)
            int n = 0;
            for (UINT y = 0; y < fh; ++y)
                for (UINT x = 0; x < fw; ++x)
                    for (int k = 0; k < 4; ++k) n += t[(y * kAtlasW + x) * 4 + k] == v ? 0 : 1;
            return n;
        };
        // (the doubled draw: the stereo pass; the per-eye redraw: the one-view pass)
        auto stereo = [&](std::vector<float>& e, std::vector<float>& f) {
            record(true);
            e = read_slice(r, colour.Get(), 0), f = read_slice(r, colour.Get(), 1);
            mv::frame_from(g, 1.0, 0);
        };
        auto perEye = [&](std::vector<float>& e, std::vector<float>& f) {
            perEyeRecord();
            e = read_slice(r, colour.Get(), 0), f = read_slice(r, colour.Get(), 1);
            mv::frame_from(g, 1.0, 0);
        };
        std::vector<float> se, sf, pe, pf, lse, lsf, lpe, lpf, fpe, fpf, nse, nsf, dpe, dpf, ese, esf, epe, epf;
        mv::set_leave_out("", false, "");
        mv::frame_from(g, 1.0, 0);
        stereo(se, sf);
        perEye(pe, pf);
        const InForce start = leave_in_force();
        errors("leave out draws: before");
        // The doubled draw left out (its vertex shader's hash): the eyes by the game's pipeline as without, the focus
        // views as cleared.
        const uint64_t leftDoubled0 = mv::count(mv::kDoubledDraws);
        leave(hash_key(vs), false, "");
        stereo(lse, lsf);
        const InForce sSet = leave_in_force();
        const int sErr = errors("leave out: the doubled draw");
        const bool sOk = lse == se && focus_not(lsf, -1.0f) == 0 && focus_not(sf, -1.0f) > 0 &&
                         mv::count(mv::kDoubledDraws) == leftDoubled0 && sSet.set == std::max(start.set, 0) + 1 &&
                         sSet.draws == 1 && sErr == 0;
        std::printf(
            "d3d12 multiview gate leave out doubled draw: eyes same=%d focus as cleared (not -1: %d), doubled=%llu, "
            "set %d left out %lld draws, errors=%d -> %s\n",
            lse == se, focus_not(lsf, -1.0f),
            static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - leftDoubled0),
            sSet.set, sSet.draws, sErr, sOk ? "PASS" : "CHECK");
        if (!sOk) std::printf("     log: %s\n", sSet.line.c_str());
        // The per-eye redraw left out: both eyes' redraws not made, the eyes as drawn (the second eye's draw after the
        // first's left-out redraw: nothing of it bound), the focus views as cleared.
        const uint64_t pe0 = mv::count(mv::kPerEyeDoubled);
        leave(hash_key(vs1), false, "");
        perEye(lpe, lpf);
        const InForce pSet = leave_in_force();
        const int pErr = errors("leave out: the per-eye redraw");
        const bool pOk = lpe == pe && focus_not(lpf, -1.0f) == 0 && focus_not(pf, -1.0f) > 0 &&
                         mv::count(mv::kPerEyeDoubled) == pe0 && pSet.set == sSet.set + 1 && pSet.draws == 2 &&
                         pErr == 0;
        std::printf(
            "d3d12 multiview gate leave out per-eye redraw: eyes same=%d focus as cleared (not -1: %d), made "
            "again=%llu, left out %lld draws, errors=%d -> %s\n",
            lpe == pe, focus_not(lpf, -1.0f), static_cast<unsigned long long>(mv::count(mv::kPerEyeDoubled) - pe0),
            pSet.draws, pErr, pOk ? "PASS" : "CHECK");
        // ... filled black: each focus view cleared in the redraw's place (its pipeline, viewports and constants put
        // back as after a redraw: the second eye drawn right).
        leave(hash_key(vs1), false, "black");
        perEye(fpe, fpf);
        const int fErr = errors("leave out: the per-eye fill");
        int fillWrong = 0;
        for (UINT y = 0; y < fh; ++y)
            for (UINT x = 0; x < fw; ++x) {
                const float* c = &fpf[(y * kAtlasW + x) * 4];
                fillWrong += c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1 ? 0 : 1;
            }
        const bool fOk = fpe == pe && fillWrong == 0 && fErr == 0 &&
                         leave_in_force().line.find("fills 2 made, 0 not possible") != std::string::npos;
        std::printf(
            "d3d12 multiview gate leave out per-eye fill: eyes same=%d focus black (not: %d), errors=%d -> %s\n",
            fpe == pe, fillWrong, fErr, fOk ? "PASS" : "CHECK");
        // The list: frozen from the focus work seen (sorted by hashes), the stereo pipeline's number left out.
        mv::leave_out_collect_frames_for_tests(2);
        leave("list", false, "");
        stereo(nse, nsf);  // (nothing left out: the list only)
        mv::frame_from(g, 1.0, 0);
        const int number = leave_list_number(shader_hash(vs));
        const bool inList = number >= 0 && nsf == sf && log_count("d3d12 multiview: leave out: list: ") > 0;
        leave("list:" + std::to_string(number), false, "");
        std::vector<float> le, lf;
        stereo(le, lf);
        const InForce nSet = leave_in_force();
        const bool nOk = inList && le == se && focus_not(lf, -1.0f) == 0 && nSet.draws == 1 &&
                         nSet.line.find("1 of 1 named pipelines used") != std::string::npos &&
                         errors("leave out: by number") == 0;
        std::printf("d3d12 multiview gate leave out list: number %d inList=%d, left out by number: eyes same=%d focus "
                    "as cleared (not -1: %d) -> %s\n",
                    number, inList, le == se, focus_not(lf, -1.0f), nOk ? "PASS" : "CHECK");
        // The dump of the per-eye pipeline: kept (its focus views drawn), its call described once.
        const int dumps0 = log_count("d3d12 multiview: leave out: dump: done"),
                  views0 = log_count("d3d12 multiview: leave out: dump: focus viewport");
        leave(hash_key(vs1), true, "");
        perEye(dpe, dpf);
        perEye(dpe, dpf);  // (described once: the second frame says nothing more)
        const int dumps = log_count("d3d12 multiview: leave out: dump: done") - dumps0,
                  views = log_count("d3d12 multiview: leave out: dump: focus viewport") - views0;
        const bool dOk = dumps == 1 && views == 1 && dpe == pe && dpf == pf && errors("leave out: the dump") == 0;
        std::printf("d3d12 multiview gate leave out dump: described %d time(s), focus viewport lines %d, drawn as "
                    "without=%d -> %s\n",
                    dumps, views, dpe == pe && dpf == pf, dOk ? "PASS" : "CHECK");
        // The key empty again: both passes as before, bit for bit. Control: the left-out passes' focus views differ.
        leave("", false, "");
        stereo(ese, esf);
        perEye(epe, epf);
        const InForce none = leave_in_force();
        const bool eOk = ese == se && esf == sf && epe == pe && epf == pf &&
                         none.line.find("(none)") != std::string::npos && errors("leave out: empty again") == 0;
        std::printf("d3d12 multiview gate leave out draws empty: stereo same=%d per-eye same=%d -> %s\n",
                    ese == se && esf == sf, epe == pe && epf == pf, eOk ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate leave out draws control: the left-out focus views same as without: doubled "
                    "%d, per-eye %d -> %s\n",
                    lsf == sf, lpf == pf, lsf != sf && lpf != pf ? "FAIL as it must" : "CHECK");
        mv::leave_out_collect_frames_for_tests(30);
        check(sOk && pOk && fOk && nOk && dOk && eOk && lsf != sf && lpf != pf,
              "leave out: a doubled draw and a per-eye redraw left out of the focus views (by hash and by number), the "
              "eyes bit-identical, the per-eye fill, the dump, the key empty again as before");
    }
