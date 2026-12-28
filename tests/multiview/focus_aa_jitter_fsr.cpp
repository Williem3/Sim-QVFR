// focus_aa's jitter and focus quality's jitter from the projections, and FSR's sign and smoke checks.
#include "multiview/focus_aa_jitter_fsr.h"

namespace mv12test {

// ---- focus_aa's jitter: from the two projections' rows, carried forward by the sequence's period ----

// focus_aa's inputs among a list's copies out of room textures: the upscaler's group (one size, three kinds), decoys
// of other sizes or kinds left out; whole double-wide copies serve both eyes.
void focus_aa_pick_checks() {
    int t[16];
    auto at = [&](int i) { return static_cast<const void*>(&t[i]); };
    std::vector<mv::AaCopy> c = {
        {at(0), 0, 1038, 519, 1},   // decoy: a half-height colour copy (a bloom level)
        {at(1), 1, 519, 416, 1},    // decoy: a depth pyramid level
        {at(2), 0, 2076, 1667, 1},  // the left eye's colour
        {at(3), 1, 2076, 1667, 1},  // ... depth
        {at(4), 2, 2076, 1667, 1},  // ... vectors
        {at(5), 0, 2076, 1667, 2},  // the right eye's colour
        {at(6), 2, 1038, 833, 2},   // decoy: the right's vectors at half size
        {at(7), 1, 2076, 1667, 2},  // the right eye's depth (no vectors at its size: not run)
    };
    const void* in[3];
    std::string why;
    const bool left =
        mv::aa_pick(c, 0, at(9), 2076, 1667, in, why) && in[0] == at(2) && in[1] == at(3) && in[2] == at(4);
    std::string whyRight;
    const bool right = !mv::aa_pick(c, 1, at(9), 2076, 1667, in, whyRight);
    // Whole double-wide copies (both eyes) for an output copied back whole.
    std::vector<mv::AaCopy> whole = {
        {at(10), 0, 4152, 1667, 3}, {at(11), 1, 4152, 1667, 3}, {at(12), 2, 4152, 1667, 3}};
    const void* w0[3];
    const void* w1[3];
    const bool both = mv::aa_pick(whole, 0, at(13), 4152, 1667, w0, why) &&
                      mv::aa_pick(whole, 1, at(13), 4152, 1667, w1, why) && w0[0] == at(10) && w1[2] == at(12);
    const bool pass = left && right && both;
    std::printf(
        "d3d12 multiview gate focus aa inputs: left eye's group among decoys %s, right eye without vectors at "
        "its size not run (%s), whole double-wide copies both eyes %s -> %s\n",
        left ? "picked" : "missed", whyRight.c_str(), both ? "yes" : "no", pass ? "PASS" : "CHECK");
    check(pass, "focus aa: the upscaler's inputs picked by size and kind, decoys left out");
    // The control: "the first copy of each kind" (the earlier rule) takes the decoys.
    const void* first[3] = {};
    for (const mv::AaCopy& x : c)
        if ((x.eyes & 1) && !first[x.kind]) first[x.kind] = x.dst;
    const bool firstWrong = first[0] == at(0) && first[1] == at(1);
    std::printf("d3d12 multiview gate focus aa inputs control: the first copy of each kind takes the decoys -> %s\n",
                firstWrong ? "FAIL as it must" : "CHECK");
    check(firstWrong, "focus aa: the control (the first of each kind) picks the decoys");
    // Readback slots across the ring's wrap: frames 30..33 in slots 14, 15, 0, 1, read in frame order.
    uint64_t slots[16] = {};
    slots[14] = 31, slots[15] = 32, slots[0] = 33, slots[1] = 34;
    const std::vector<uint32_t> order = mv::slots_in_frame_order(slots, 37, 3);
    const bool wrapOk = order.size() == 4 && order[0] == 14 && order[1] == 15 && order[2] == 0 && order[3] == 1;
    const std::vector<uint32_t> early = mv::slots_in_frame_order(slots, 35, 3);
    std::printf(
        "d3d12 multiview gate focus aa readback order: across the wrap %u %u %u %u, %zu ready 2 frames later "
        "-> %s\n",
        order.size() > 0 ? order[0] : 99, order.size() > 1 ? order[1] : 99, order.size() > 2 ? order[2] : 99,
        order.size() > 3 ? order[3] : 99, early.size(), wrapOk && early.size() == 2 ? "PASS" : "CHECK");
    check(wrapOk && early.size() == 2, "focus aa: readback slots read in frame order across the wrap, lag kept");
    mv::JitterSequence seq;  // (the sequence fed in slot order would restart at the wrap: control)
    seq.add(32, 0.1f, 0.1f);
    seq.add(33, 0.2f, 0.2f);
    seq.add(31, 0.3f, 0.3f);
    std::printf(
        "d3d12 multiview gate focus aa readback order control: fed by slot (31 after 33): the sequence "
        "restarts (%zu kept) -> %s\n",
        seq.v.size(), seq.v.size() == 1 ? "FAIL as it must" : "CHECK");
    check(seq.v.size() == 1, "focus aa: the control (slot order) breaks the sequence");
    // A cut: the view's rotation or translation jumps; driving speed doesn't.
    float a[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {10, 2, 300, 1}};
    float drive[4][4], turned[4][4];
    std::memcpy(drive, a, sizeof(a));
    std::memcpy(turned, a, sizeof(a));
    drive[3][2] += 1.4f;                                                      // 300 km/h at 60 Hz
    turned[0][0] = 0, turned[0][2] = -1, turned[2][0] = 1, turned[2][2] = 0;  // a 90 degree turn
    const bool cut = !mv::view_jump(a, drive) && mv::view_jump(a, turned);
    std::printf("d3d12 multiview gate focus aa cut: a frame at 300 km/h %s, a 90 degree turn %s -> %s\n",
                mv::view_jump(a, drive) ? "cut" : "kept", mv::view_jump(a, turned) ? "cut" : "kept",
                cut ? "PASS" : "CHECK");
    check(cut, "focus aa: a camera cut told from driving");
    // Slice 1's freshness after our hand-back into the room the game's copy writes (the copy itself writes slice 0).
    mv::SliceWrites wr;
    mv::slice_written(wr, 7, true);
    const bool fresh = !mv::slice1_stale(wr);
    mv::SliceWrites before;
    mv::slice_written(before, 7, false, nullptr, "a copy from a texture outside the room (slice 1 not written)");
    std::printf(
        "d3d12 multiview gate focus aa freshness: the game's copy with our hand-back: slice 1 %s; without "
        "it %s -> %s\n",
        fresh ? "fresh" : "stale", mv::slice1_stale(before) ? "stale (FAIL as it must)" : "fresh",
        fresh && mv::slice1_stale(before) ? "PASS" : "CHECK");
    check(fresh && mv::slice1_stale(before), "focus aa: slice 1 fresh after the hand-back, stale without");
}

// The jitter from the drawn projections' offset terms, on ACE's own numbers (kit f1d2, DLAA 778x625 per eye, Pimax
// fields of view mirrored): the x rows' col 2 per eye and the y rows' (both eyes the same), w row 0 0 -1 0; ACE told
// NGX x, y for the same frames (Halton 2 and 3, 8 phases). ACE's single-pass stereo draws half its x: expected
// x = NGX x x 0.5, y = NGX y.
void focus_aa_offset_jitter_checks() {
    static const float kOff[8][3] = {{-0.168891f, 0.168249f, -0.00124444f}, {-0.168088f, 0.169052f, -0.000177778f},
                                     {-0.168731f, 0.168409f, 0.000888889f}, {-0.168409f, 0.168731f, -0.000888889f},
                                     {-0.169052f, 0.168088f, 0.000177778f}, {-0.168008f, 0.169132f, 0.00124444f},
                                     {-0.16857f, 0.16857f, -0.000533333f},  {-0.168249f, 0.168891f, 0.000533333f}};
    static const float kNgx[8][2] = {{0.25f, -0.3889f}, {-0.375f, -0.0556f}, {0.125f, 0.2778f}, {-0.125f, -0.2778f},
                                     {0.375f, 0.0556f}, {-0.4375f, 0.3889f}, {0.0f, -0.1667f},  {-0.25f, 0.1667f}};
    const float eyeW = 778, eyeH = 625;
    mv::OffsetJitter oj;
    bool offsetsOk = true;
    for (int f = 1; f <= 24; ++f) {  // three periods, from frame 1 (the log's numbering)
        const float* o = kOff[(f - 1) % 8];
        float drawn[2][3][4] = {};
        for (int e = 0; e < 2; ++e) {
            const float x[4] = {0.8159f, 0, o[e], 0}, y[4] = {0, 1.01596f, o[2], 0}, w[4] = {0, 0, -1, 0};
            std::copy(x, x + 4, drawn[e][0]);
            std::copy(y, y + 4, drawn[e][1]);
            std::copy(w, w + 4, drawn[e][2]);
        }
        float l[2], r[2];
        offsetsOk = mv::projection_offsets(drawn[0], l) && mv::projection_offsets(drawn[1], r) && offsetsOk;
        oj.add(static_cast<uint64_t>(f), l[0], r[0], (l[1] + r[1]) * 0.5f);
    }
    float worst = 0, gapMax = 0;
    bool all = true;
    for (int f = 9; f <= 24; ++f) {
        float j[2], px[2], gap = 0;
        if (!oj.ndc(static_cast<uint64_t>(f), j, &gap)) {
            all = false;
            continue;
        }
        mv::ndc_to_eye_px(j, eyeW, eyeH, px);
        const float* n = kNgx[(f - 1) % 8];
        worst = std::max({worst, std::fabs(px[0] - n[0] * 0.5f), std::fabs(px[1] - n[1])});
        gapMax = std::max(gapMax, std::fabs(gap * eyeW * 0.5f));
    }
    mv::OffsetJitter still;  // (a projection that doesn't change: no jitter, 0)
    for (int f = 1; f <= 4; ++f) still.add(static_cast<uint64_t>(f), 0.168f, -0.170f, 0.001f);
    float js[2] = {1, 1};
    const bool stillZero = still.ndc(4, js) && js[0] == 0 && js[1] == 0;
    mv::OffsetJitter early;  // (less than two periods: no jitter told yet)
    for (int f = 1; f <= 8; ++f) early.add(static_cast<uint64_t>(f), kOff[f - 1][0] * -1, kOff[f - 1][1] * -1, 0);
    float je[2];
    const bool earlyNone = !early.ndc(8, je);
    const bool pass = offsetsOk && all && oj.period() == 8 && worst < 0.002f && stillZero && earlyNone;
    std::printf(
        "d3d12 multiview gate focus aa offset jitter: period=%zu worst=%.5f px (x = NGX x 0.5, y = NGX y) "
        "no_change_zero=%d early_none=%d -> %s\n",
        oj.period(), worst, stillZero ? 1 : 0, earlyNone ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL line)");
    std::printf(
        "d3d12 multiview gate focus aa offset jitter control: a per-eye running mean for x, off by up to %.4f "
        "px -> %s\n",
        gapMax, gapMax > 0.02f ? "FAIL as it must" : "CHECK (no difference: the control proves nothing)");
    check(pass && gapMax > 0.02f,
          "focus aa jitter: from the drawn projections' offset terms alone, ACE's x is its NGX x x 0.5 (the eye pair) "
          "and y its NGX y (less the period's mean), to 0.002 px; no change: 0; under two periods: none");
}

// Focus quality's jitter (ace_multiview_focus_jitter): focus views drawn at 50% of a 96 output (48, density 3) shifted
// by our 32-phase jitter less the eye's predicted one (ACE's 8 phases), over 32 frames.
void focus_quality_jitter_checks() {
    mv::Geometry g;
    g.eyeW = g.eyeH = 64;
    g.box = g.boxY = 0.25;
    g.focusW = g.focusH = 48;
    g.outW = g.outH = 96;
    g.renderScale = 0.5f;
    uint32_t rect[2][4];
    float density[2];
    mv::focus_rects(g, rect, density);
    const uint32_t phases = simqvfr::dlss::jitter_phases(0.5);
    // (a) A sub-pixel edge at eye NDC 0.013, -0.021, drawn with the eye's jitter (eye px as drawn, x right, y down)
    // through the focus rows: its focus pixel less the jitter told is the same every frame; told without the shift
    // (the control) it wanders. (b) The mask read at that focus pixel, through rows 2-5, lands on the eye pixel the
    // eye pass drew it at; with rows 2-5 unshifted (the control) up to half a focus pixel off.
    const double x0 = 0.013, y0 = -0.021;
    double posLessTold[2][2] = {{1e9, -1e9}, {1e9, -1e9}}, unshiftedTold[2] = {1e9, -1e9};
    double maskErr = 0, maskErrUnshifted = 0;
    std::set<std::pair<float, float>> told;
    for (uint64_t n = 1; n <= 32; ++n) {
        float eye[2];
        mv::focus_own_jitter(n, 8, eye);  // (ACE's 8 phases, as the eye's)
        float own[2], shift[2], t[2];
        mv::focus_own_jitter(n, phases, own);
        mv::focus_core_shift(own, eye, density, shift);
        mv::Geometry s = g;
        for (int e = 0; e < 2; ++e) s.shift[e][0] = shift[0], s.shift[e][1] = shift[1];
        s.coreShift = true;
        mv::focus_told_shifted(eye, density, shift, t);
        told.insert({t[0], t[1]});
        float rows[mv::kRows * 4], plain[mv::kRows * 4];
        mv::remap_rows(s, true, rows);
        std::memcpy(plain, rows, sizeof(rows));
        mv::shift_pixel_rows(s, rows);
        const double nx = x0 + 2.0 * eye[0] / g.eyeW, ny = y0 - 2.0 * eye[1] / g.eyeH;  // (the eye's jittered NDC)
        const double fx = nx * rows[0] + rows[2], fy = ny * rows[1] + rows[3];          // (focus NDC, w 1)
        const double px = (fx + 1) * 0.5 * g.focusW, py = (1 - fy) * 0.5 * g.focusH;    // (focus px)
        const double d[2] = {px - t[0], py - t[1]};
        for (int c = 0; c < 2; ++c)
            posLessTold[c][0] = std::min(posLessTold[c][0], d[c]),
            posLessTold[c][1] = std::max(posLessTold[c][1], d[c]);
        const double u = px - density[0] * eye[0];
        unshiftedTold[0] = std::min(unshiftedTold[0], u), unshiftedTold[1] = std::max(unshiftedTold[1], u);
        const double ex = (nx + 1) * 0.5 * g.eyeW, ey = (1 - ny) * 0.5 * g.eyeH;  // (the eye pass's pixel, left eye)
        const double mx = rows[10] + (px - rows[8]) * rows[12], my = rows[11] + (py - rows[9]) * rows[13];
        const double ux = plain[10] + (px - plain[8]) * plain[12], uy = plain[11] + (py - plain[9]) * plain[13];
        maskErr = std::max(maskErr, std::max(std::fabs(mx - ex), std::fabs(my - ey)) * density[0]);
        maskErrUnshifted = std::max(maskErrUnshifted, std::max(std::fabs(ux - ex), std::fabs(uy - ey)) * density[0]);
    }
    const double spread = std::max(posLessTold[0][1] - posLessTold[0][0], posLessTold[1][1] - posLessTold[1][0]);
    const bool edgeOk = phases == 32 && told.size() == 32 && spread < 1e-3;
    std::printf(
        "d3d12 multiview gate focus-quality jitter: phases=%u told distinct=%zu of 32 frames; edge position less told: "
        "spread %.2g focus px -> %s\n",
        phases, told.size(), spread, edgeOk ? "PASS" : "CHECK (see the numbers)");
    const double uSpread = unshiftedTold[1] - unshiftedTold[0];
    std::printf(
        "d3d12 multiview gate focus-quality jitter control: told without the shift, spread %.3f focus px -> %s\n",
        uSpread, uSpread > 0.25 ? "FAIL as it must" : "CHECK (the control can't tell)");
    check(edgeOk && uSpread > 0.25, "focus quality: the jitter told is how far the focus pass moved, 32 phases");
    const bool maskOk = maskErr < 1e-3;
    std::printf("d3d12 multiview gate focus-quality mask read: rows 2-5 moved, off by %.2g focus px -> %s\n", maskErr,
                maskOk ? "PASS" : "CHECK");
    std::printf(
        "d3d12 multiview gate focus-quality mask read control: rows 2-5 unshifted, off by up to %.3f focus px -> %s\n",
        maskErrUnshifted, maskErrUnshifted > 0.1 ? "FAIL as it must" : "CHECK (the control can't tell)");
    check(maskOk && maskErrUnshifted > 0.1, "focus quality: a mask read lands on its own pixel with rows 2-5 shifted");
    // (f) The jitter check (focus_jitter_check): the slot's clip rows plus the eye's measured jitter x density is the
    // told jitter, the prediction a bit off (0.01 px) every frame: agree over 32 frames, a few lines per eye and mode.
    // Controls: the shift drawn with the sign flipped (-1), and ACE's raw NGX x (2x what it draws) told: DISAGREE,
    // and past three the core's jitter goes for the session.
    {
        mv::FocusJitterWatch watch, flippedWatch;
        float worst = 0, flippedBest = 1e9f;
        uint32_t rawDisagreed = 0;
        uint32_t said = 0;
        bool fell = false, flippedFell = false;
        for (uint64_t n = 1; n <= 32; ++n) {
            float pred[2], own[2], shift[2], flippedShift[2], measured[2], toldNow[2], rawTold[2];
            mv::focus_own_jitter(n, 8, pred);
            measured[0] = pred[0] + 0.01f, measured[1] = pred[1] - 0.01f;
            mv::focus_own_jitter(n, phases, own);
            mv::focus_core_shift(own, pred, density, shift);
            for (int c = 0; c < 2; ++c) flippedShift[c] = -shift[c];
            mv::focus_told_shifted(measured, density, shift, toldNow);
            const float raw[2] = {2 * measured[0], measured[1]};
            mv::focus_told_shifted(raw, density, shift, rawTold);
            mv::Geometry s = g, f = g;
            for (int e = 0; e < 2; ++e)
                for (int c = 0; c < 2; ++c) s.shift[e][c] = shift[c], f.shift[e][c] = flippedShift[c];
            s.coreShift = f.coreShift = true;
            float row[2], disp[2], frow[2], fdisp[2], rdisp[2];
            mv::focus_row_displacement(s, 0, row);
            mv::focus_row_displacement(f, 0, frow);
            const float gap = mv::focus_jitter_gap(row, measured, density, toldNow, disp);
            const float fgap = mv::focus_jitter_gap(frow, measured, density, toldNow, fdisp);
            const float rgap = mv::focus_jitter_gap(row, measured, density, rawTold, rdisp);
            worst = std::max(worst, gap);
            flippedBest = std::min(flippedBest, fgap);
            rawDisagreed += rgap > mv::FocusJitterWatch::kTolerance ? 1 : 0;
            bool fellNow = false;
            said += watch.note(0, n <= 16 ? 0.5f : 0.67f, gap <= mv::FocusJitterWatch::kTolerance, fellNow) ? 1 : 0;
            fell = fell || fellNow;
            if (n <= 3) flippedWatch.note(0, 0.5f, fgap <= mv::FocusJitterWatch::kTolerance, fellNow);
            flippedFell = flippedFell || fellNow;
        }
        const bool ok = worst <= mv::FocusJitterWatch::kTolerance && !fell && !watch.fallback && said == 6;
        std::printf(
            "d3d12 multiview gate focus-quality jitter check: 32 frames, worst gap %.2g focus px, lines said %u (3 per "
            "mode, 2 modes), fallback=%d -> %s\n",
            worst, said, watch.fallback, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate focus-quality jitter check control: sign flipped, smallest gap %.3f px, fallback "
            "after 3=%d; ACE's raw NGX x toldNow, %u of 32 frames disagree -> %s\n",
            flippedBest, flippedWatch.fallback, rawDisagreed,
            flippedBest > mv::FocusJitterWatch::kTolerance && flippedFell && rawDisagreed >= 3
                ? "FAIL as it must"
                : "CHECK (the control can't tell)");
        check(ok && flippedBest > mv::FocusJitterWatch::kTolerance && flippedFell && flippedWatch.fallback &&
                  rawDisagreed >= 3,
              "focus quality: the jitter check agrees with the rows and the measured jitter; flipped or raw disagree");
    }
    // (c) The rows without the core's shift (DLAA, the key off): shift_pixel_rows leaves every byte.
    {
        mv::Geometry s = g;
        s.shift[0][0] = 0.3f;  // (the mod's own stage-3 shift: not ours)
        float a[mv::kRows * 4], b[mv::kRows * 4];
        mv::remap_rows(s, true, a);
        std::memcpy(b, a, sizeof(a));
        mv::shift_pixel_rows(s, b);
        float pa[mv::kRows * 4], pb[mv::kRows * 4];
        mv::per_eye_rows(s, 0, pa);
        std::memcpy(pb, pa, sizeof(pa));
        mv::shift_per_eye_rows(s, 0, pb);
        const bool same = std::memcmp(a, b, sizeof(a)) == 0 && std::memcmp(pa, pb, sizeof(pa)) == 0;
        std::printf("d3d12 multiview gate focus-quality rows unshifted: not the core's shift, bytes kept=%d -> %s\n",
                    same, same ? "PASS" : "CHECK");
        check(same, "focus quality: rows without the core's shift keep every byte");
    }
    // (d) The slot watch: an image of two slots with different shifts counted; past 8 the game's jitter for the
    // session. Two slots with the same shift, one slot, none: never. Control: 8 such images, still ours.
    {
        mv::FocusShiftWatch w;
        bool mixedNow = false;
        const uint32_t one = w.take(0b1, 0, false, mixedNow);
        const bool oneMixed = mixedNow;
        w.take(0b11, 1, false, mixedNow);
        const bool sameMixed = mixedNow;
        const uint32_t kept = w.take(0, 1, false, mixedNow);
        mv::FocusShiftWatch eight;
        for (int i = 0; i < 8; ++i) eight.take(0b110, 2, true, mixedNow);
        mv::FocusShiftWatch nine = eight;
        nine.take(0b11, 1, true, mixedNow);
        const bool ok = one == 0 && !oneMixed && !sameMixed && kept == 1 && w.mixed == 0 && nine.mixed == 9 &&
                        nine.fallback && mixedNow;
        std::printf(
            "d3d12 multiview gate focus-quality slot watch: one slot mixed=%d, same shifts mixed=%d, none keeps slot "
            "%u; 9 images of two slots: mixed=%llu fallback=%d -> %s\n",
            oneMixed, sameMixed, kept, static_cast<unsigned long long>(nine.mixed), nine.fallback,
            ok ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate focus-quality slot watch control: 8 such images, fallback=%d -> %s\n",
                    eight.fallback, !eight.fallback ? "FAIL as it must" : "CHECK");
        check(ok && !eight.fallback, "focus quality: two slots in one image counted, the game's jitter past 8");
    }
    // (e) The slots by submission: frame f's lists draw with slot f % 8 (each slot its own shift). Each frame the next
    // frame's list is recorded before this frame's trigger but submitted after it: not mixed, 12 frames. One image
    // really drawn from two slots (a list of the next slot submitted before the trigger): mixed. Control: one global
    // mask at record time, as before: every early-recorded frame counted mixed, the game's jitter past 8.
    {
        const auto bit = [](uint32_t f) { return 1u << (f % 8); };
        mv::ShiftSlotsSubmitted sub;
        mv::FocusShiftWatch early, control;
        uint32_t global = 0, drawnOk = 0;
        bool mixedNow = false;
        global |= bit(0);  // (frame 0's first list, recorded)
        sub.add(bit(0), 0);
        for (uint32_t f = 0; f < 12; ++f) {
            global |= bit(f + 1);  // the next frame's list recorded early (not submitted yet)
            global |= bit(f);      // this frame's trigger list, its focus draws before the trigger
            control.take(global, f % 8, (global & (global - 1)) != 0, mixedNow);
            global = 0;
            uint32_t used = 0, latest = UINT32_MAX;
            sub.take(bit(f), f % 8, used, latest);  // the trigger list submitted
            drawnOk += early.take(used, latest, (used & (used - 1)) != 0, mixedNow) == f % 8 ? 1 : 0;
            sub.add(bit(f + 1), (f + 1) % 8);  // the early list submitted after it
        }
        mv::ShiftSlotsSubmitted two;
        mv::FocusShiftWatch real;
        two.add(bit(1), 1);
        two.add(bit(2), 2);  // (submitted before the trigger: part of its image)
        uint32_t used = 0, latest = UINT32_MAX;
        two.take(bit(2), 2, used, latest);
        const uint32_t toldSlot = real.take(used, latest, (used & (used - 1)) != 0, mixedNow);
        const bool realMixed = mixedNow;
        const bool ok = early.mixed == 0 && !early.fallback && drawnOk == 12 && realMixed && real.mixed == 1 &&
                        toldSlot == 2 && used == (bit(1) | bit(2));
        std::printf(
            "d3d12 multiview gate focus-quality slots by submission: next frame recorded early, 12 frames: mixed=%llu "
            "slot_right=%u fallback=%d; one image of two submitted slots: mixed=%d (slots %02x, told slot %u) -> "
            "%s\n",
            static_cast<unsigned long long>(early.mixed), drawnOk, early.fallback, realMixed, used, toldSlot,
            ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate focus-quality slots by submission control: one global mask at record time, "
            "mixed=%llu "
            "fallback=%d -> %s\n",
            static_cast<unsigned long long>(control.mixed), control.fallback,
            control.fallback ? "FAIL as it must" : "CHECK (the control can't tell)");
        check(ok && control.fallback,
              "focus quality: an image's slots are those of the lists submitted for it; the next frame recorded early "
              "never mixes, one image of two slots does");
    }
    // Texture detail's levels: -0.58, -0.79, -1 at 67, 58, 50%, the focus clamp -2..0; the eyes' 0..4 (the control).
    {
        const float q = mv::focus_mip_levels(64, 64, 96, 96), b = mv::focus_mip_levels(56, 56, 96, 96),
                    p = mv::focus_mip_levels(48, 48, 96, 96), deep = mv::focus_mip_clamp(-3.0f),
                    up = mv::focus_mip_clamp(1.0f), nan = mv::focus_mip_clamp(std::nanf(""));
        float rows[mv::kRows * 4] = {};
        mv::periphery_mip_rows(rows, 1.5f, 0.0f);
        mv::focus_mip_rows(rows, p);
        const bool ok = std::fabs(q + 0.585f) < 0.01f && std::fabs(b + 0.778f) < 0.01f && p == -1.0f && deep == -2.0f &&
                        up == 0.0f && nan == 0.0f && rows[26] == -1.0f && rows[25] == 1.5f;
        std::printf(
            "d3d12 multiview gate focus-quality mip levels: 67%% %.3f 58%% %.3f 50%% %.3f; clamp -3->%.0f 1->%.0f "
            "NaN->%.0f; rows 6.y %.1f 6.z %.1f -> %s\n",
            q, b, p, deep, up, nan, rows[25], rows[26], ok ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate focus-quality mip levels control: the eyes' clamp at 50%%: %.0f -> %s\n",
                    mv::periphery_mip_clamp(p), mv::periphery_mip_clamp(p) == 0.0f ? "FAIL as it must" : "CHECK");
        check(ok, "focus quality: the focus views' levels log2(drawn / output), clamped -2..0, the eyes' kept");
    }
}

void focus_aa_jitter_checks() {
    // A projection (x, y, w rows; w = z_view), the drawn one with a jitter of 0.25, -0.375 eye px at 2000 x 1600.
    mv::JitterRows r{};
    const float px[2] = {0.25f, -0.375f}, eyeW = 2000, eyeH = 1600;
    const float jx = px[0] * 2 / eyeW, jy = -px[1] * 2 / eyeH;  // NDC
    const float plain[3][4] = {{1.2f, 0, 0.1f, 0}, {0, 1.5f, -0.05f, 0}, {0, 0, 1, 0}};
    std::memcpy(r.plain, plain, sizeof(plain));
    std::memcpy(r.drawn, plain, sizeof(plain));
    for (int i = 0; i < 4; ++i) r.drawn[0][i] += jx * plain[2][i], r.drawn[1][i] += jy * plain[2][i];
    float got[2], residual = 1;
    const bool ok = mv::jitter_of(r, eyeW, eyeH, got, residual);
    const bool pass = ok && std::fabs(got[0] - px[0]) < 1e-4f && std::fabs(got[1] - px[1]) < 1e-4f && residual < 1e-5f;
    std::printf(
        "d3d12 multiview gate focus aa jitter: drawn - plain rows -> %.4f, %.4f px (wanted 0.25, -0.375), "
        "residual %.2g -> %s\n",
        got[0], got[1], residual, pass ? "PASS" : "CHECK");
    check(pass, "focus aa: the jitter from the projections' rows, in eye pixels (x right, y down)");
    // The control: the rows differ by more than a jitter (a rotation): the residual says so.
    mv::JitterRows bent = r;
    bent.drawn[0][1] += 0.2f;
    float g2[2], res2 = 0;
    mv::jitter_of(bent, eyeW, eyeH, g2, res2);
    std::printf(
        "d3d12 multiview gate focus aa jitter control: projections that differ by more than a jitter, "
        "residual %.2g -> %s\n",
        res2, res2 > 1e-3f ? "FAIL as it must" : "CHECK (taken for a jitter)");
    check(res2 > 1e-3f, "focus aa: projections that differ by more than a jitter aren't taken for one");
    // The sequence: an 8-phase Halton read 3 frames late, carried to the frame being recorded.
    mv::JitterSequence seq;
    float h[8][2];
    for (int i = 0; i < 8; ++i) mv::own_jitter(static_cast<uint64_t>(i + 1), h[i]);
    for (uint64_t f = 100; f < 120; ++f) seq.add(f, h[f % 8][0], h[f % 8][1]);
    int wrong = 0;
    for (uint64_t f = 120; f < 124; ++f) {
        float out[2];
        wrong += !seq.at(f, out) || out[0] != h[f % 8][0] || out[1] != h[f % 8][1] ? 1 : 0;
    }
    float known[2];
    const bool inside = seq.at(105, known) && known[0] == h[105 % 8][0];
    mv::JitterSequence gap = seq;
    gap.add(200, 0.1f, 0.1f);  // (a gap: the sequence starts again)
    float none[2];
    const bool reset = gap.v.size() == 1 && !gap.at(205, none);
    std::printf(
        "d3d12 multiview gate focus aa jitter sequence: period %zu, 4 frames ahead wrong=%d, a past frame %s, "
        "a gap restarts it %s -> %s\n",
        seq.period(), wrong, inside ? "read" : "missed", reset ? "yes" : "no",
        seq.period() == 8 && !wrong && inside && reset ? "PASS" : "CHECK");
    check(seq.period() == 8 && !wrong && inside && reset,
          "focus aa: the jitter sequence carried forward by its period; a gap restarts it");
}

// FSR's jitter sign and units as focus_aa hands them over: a static pattern drawn with a sub-pixel jitter each frame
// (a projection jitter of +j pixels moves the content +j: each pixel then shows the pattern at its centre - j), FSR
// told j (eye pixels, x right, y down) must converge to the unjittered pattern; told -j it must not.
float fsr_sign_run(ID3D12Device* dev, ID3D12CommandQueue* q, float sign) {
    constexpr UINT W = 96, H = 96, kFrames = 32;
    unsigned result = 0;
    simqvfr::fsr::View12* v = simqvfr::fsr::create12(dev, W, H, W, H, false, false, result);
    if (!v) return -1;
    auto pattern = [](float x, float y) {
        return 0.5f + 0.35f * std::sin(6.2831853f * x / 3.7f) * std::cos(6.2831853f * y / 4.3f);
    };
    auto half = [](float f) {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        const uint32_t sign = (b >> 16) & 0x8000u;
        const int e = static_cast<int>((b >> 23) & 0xff) - 127 + 15;
        if (e <= 0) return static_cast<uint16_t>(sign);
        uint32_t m = (b >> 13) & 0x3ffu;
        if (b & 0x1000u) ++m;  // (rounded)
        return static_cast<uint16_t>(sign | ((static_cast<uint32_t>(e) << 10) + m));
    };
    auto unhalf = [](uint16_t h) {
        const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
        const uint32_t b = e == 0 ? sign : sign | ((e - 15 + 127) << 23) | (m << 13);
        float f;
        std::memcpy(&f, &b, 4);
        return f;
    };
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](DXGI_FORMAT f, bool uav, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    W,
                                    H,
                                    1,
                                    1,
                                    f,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    constexpr UINT kPitch = W * 8;  // (768: 256-aligned)
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 n, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0, n, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ComPtr<ID3D12Resource> colour = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, false, read),
                           depth = tex(DXGI_FORMAT_R32_FLOAT, false, read),
                           vectors = tex(DXGI_FORMAT_R16G16_FLOAT, false, read),
                           output = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> upload = buf(up, uint64_t(kPitch) * H * 3, D3D12_RESOURCE_STATE_GENERIC_READ),
                           back = buf(rb, uint64_t(kPitch) * H, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&l));
    l->Close();
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    float rms = -1;
    for (UINT frame = 0; frame < kFrames; ++frame) {
        float j[2];
        mv::own_jitter(frame + 1, j);  // (Halton 2, 3: sub-pixel, in [-0.5, 0.5))
        uint8_t* p = nullptr;
        upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const uint16_t c = half(pattern(x + 0.5f - j[0], y + 0.5f - j[1]));
                const uint16_t px[4] = {c, c, c, half(1.0f)};
                std::memcpy(p + y * kPitch + x * 8, px, 8);
                const float d = 0.5f;
                std::memcpy(p + uint64_t(kPitch) * H + y * kPitch + x * 4, &d, 4);
                std::memset(p + uint64_t(kPitch) * H * 2 + y * kPitch + x * 4, 0, 4);
            }
        upload->Unmap(0, nullptr);
        al->Reset();
        l->Reset(al.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b[3] = {};
        ID3D12Resource* ins[3] = {colour.Get(), depth.Get(), vectors.Get()};
        const DXGI_FORMAT fm[3] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT};
        for (int i = 0; i < 3; ++i) b[i].Transition = {ins[i], 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
        l->ResourceBarrier(3, b);
        for (int i = 0; i < 3; ++i) {
            D3D12_TEXTURE_COPY_LOCATION dst{ins[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = {uint64_t(kPitch) * H * i, {fm[i], W, H, 1, kPitch}};
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        for (int i = 0; i < 3; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        l->ResourceBarrier(3, b);
        simqvfr::fsr::Evaluation e;
        e.width = W, e.height = H, e.reset = frame == 0;
        e.jitterX = sign * j[0], e.jitterY = sign * j[1];
        simqvfr::fsr::Resources12 r;
        r.colour = colour.Get(), r.depth = depth.Get(), r.vectors = vectors.Get(), r.output = output.Get();
        simqvfr::fsr::evaluate12(l.Get(), v, r, e, result);
        if (frame + 1 == kFrames) {
            b[0].Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_COPY_SOURCE};
            l->ResourceBarrier(1, b);
            D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                from{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            to.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, kPitch}};
            l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        l->Close();
        ID3D12CommandList* lists[] = {l.Get()};
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence.Get(), frame + 1);
        fence->SetEventOnCompletion(frame + 1, ev);
        WaitForSingleObject(ev, 30000);
    }
    CloseHandle(ev);
    if (dev->GetDeviceRemovedReason() == S_OK) {
        uint8_t* p = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(&p));
        double sum = 0;
        int n = 0;
        for (UINT y = 8; y < H - 8; ++y)
            for (UINT x = 8; x < W - 8; ++x) {
                uint16_t h;
                std::memcpy(&h, p + y * kPitch + x * 8, 2);
                const double d = unhalf(h) - pattern(x + 0.5f, y + 0.5f);
                sum += d * d, ++n;
            }
        back->Unmap(0, nullptr);
        rms = static_cast<float>(std::sqrt(sum / n));
    }
    simqvfr::fsr::release12(v, 0);
    simqvfr::fsr::collect12(simqvfr::fsr::kRetireFrames12);
    return rms;
}
void fsr_sign_checks(ID3D12Device* dev) {
    ComPtr<ID3D12CommandQueue> q;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (!dev || FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return;
    const float right = fsr_sign_run(dev, q.Get(), 1.0f), wrong = fsr_sign_run(dev, q.Get(), -1.0f),
                still = fsr_sign_run(dev, q.Get(), 0.0f);
    const bool pass = right >= 0 && wrong >= 0 && right < 0.7f * wrong && right < 0.7f * still;
    std::printf(
        "d3d12 multiview gate fsr jitter sign: a jittered pattern's error to the unjittered one, FSR told +j "
        "%.4f, told 0 %.4f -> %s\n",
        right, still, pass ? "PASS" : "CHECK (our sign or units aren't FSR's)");
    check(pass, "fsr: told the jitter as focus_aa tells it, FSR converges to the unjittered pattern");
    std::printf("d3d12 multiview gate fsr jitter sign control: told -j %.4f -> %s\n", wrong,
                wrong > right / 0.7f ? "FAIL as it must" : "CHECK (the sign makes no difference)");
    check(wrong > right / 0.7f, "fsr: the control (the jitter's sign turned) converges worse");
}

// FSR's D3D12-direct entry once on synthetic inputs (a hardware adapter, else WARP): the output not all zero. Skipped
// (a note) when this build has no FSR SDK or AMD's DLLs aren't in SIM_QVFR_FFX_DLL_DIR (or beside the test).
void fsr_smoke_checks() {
    if (!simqvfr::fsr::built_in()) {
        std::puts("note fsr smoke: this build has no FSR SDK (FFX_SDK_DIR unset): skipped");
        return;
    }
    wchar_t dir[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"SIM_QVFR_FFX_DLL_DIR", dir, MAX_PATH);
    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev))))
            break;
    }
    if (!dev) {
        ComPtr<IDXGIAdapter> warp;
        factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
        D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    }
    std::string why;
    if (!dev || !simqvfr::fsr::start12(dev.Get(), dir, simqvfr::fsr::Provider::Newest, why)) {
        std::printf("note fsr smoke: FSR not started (%s): skipped\n", why.c_str());
        return;
    }
    constexpr UINT W = 64, H = 64;
    unsigned result = 0;
    simqvfr::fsr::View12* v = simqvfr::fsr::create12(dev.Get(), W, H, W, H, true, true, result);
    check(v != nullptr, "fsr smoke: a D3D12-direct context on our device");
    if (!v) {
        std::printf("note fsr smoke: create12 result 0x%08x\n", result);
        return;
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](DXGI_FORMAT f, bool uav, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    W,
                                    H,
                                    1,
                                    1,
                                    f,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 n, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0, n, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ComPtr<ID3D12Resource> colour = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST),
                           depth = tex(DXGI_FORMAT_R32_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST),
                           vectors = tex(DXGI_FORMAT_R16G16_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST),
                           output = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    constexpr UINT kPitch = W * 8;  // (512: aligned)
    ComPtr<ID3D12Resource> upload = buf(up, kPitch * H * 3, D3D12_RESOURCE_STATE_GENERIC_READ),
                           back = buf(rb, kPitch * H, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* p = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
    const uint16_t halfHalf = 0x3800;                                           // 0.5
    for (UINT i = 0; i < W * H * 4; ++i) std::memcpy(p + i * 2, &halfHalf, 2);  // colour 0.5
    const float d5 = 0.5f;
    for (UINT i = 0; i < W * H; ++i) std::memcpy(p + kPitch * H + i * 4, &d5, 4);  // depth 0.5
    std::memset(p + 2 * kPitch * H, 0, kPitch * H);                                // vectors 0
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&l));
    auto put = [&](ID3D12Resource* t, DXGI_FORMAT f, UINT bpp, UINT64 at) {
        D3D12_TEXTURE_COPY_LOCATION dst{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = {at, {f, W, H, 1, std::max<UINT>(W * bpp, 256)}};
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    };
    put(colour.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 0);
    put(depth.Get(), DXGI_FORMAT_R32_FLOAT, 4, kPitch * H);
    put(vectors.Get(), DXGI_FORMAT_R16G16_FLOAT, 4, 2 * kPitch * H);
    D3D12_RESOURCE_BARRIER b[3] = {};
    b[0].Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[1].Transition = {depth.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[2].Transition = {vectors.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    l->ResourceBarrier(3, b);
    simqvfr::fsr::Evaluation e;
    e.width = W, e.height = H, e.reset = true;
    simqvfr::fsr::Resources12 r;
    r.colour = colour.Get(), r.depth = depth.Get(), r.vectors = vectors.Get(), r.output = output.Get();
    const bool evaluated = simqvfr::fsr::evaluate12(l.Get(), v, r, e, result);
    b[0].Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, b);
    D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        from{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, kPitch}};
    l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> f;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
    q->Signal(f.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    f->SetEventOnCompletion(1, ev);
    const bool done = WaitForSingleObject(ev, 30000) == WAIT_OBJECT_0;
    CloseHandle(ev);
    int nonZero = 0;
    if (done) {
        back->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT i = 0; i < W * H * 4; ++i) {
            uint16_t hv;
            std::memcpy(&hv, p + i * 2, 2);
            nonZero += (hv & 0x7fff) ? 1 : 0;
        }
        back->Unmap(0, nullptr);
    }
    const bool pass = evaluated && done && dev->GetDeviceRemovedReason() == S_OK && nonZero > 0;
    std::printf(
        "d3d12 multiview gate fsr smoke: FSR %s on %s, evaluate12 %s (0x%08x), output %d of %u values not "
        "zero -> %s\n",
        simqvfr::fsr::provider_in_use().c_str(), dir[0] ? "the DLLs of SIM_QVFR_FFX_DLL_DIR" : "the DLLs found",
        evaluated ? "ok" : "failed", result, nonZero, W * H * 4, pass ? "PASS" : "CHECK");
    check(pass, "fsr smoke: one D3D12-direct evaluation on synthetic inputs writes the output");
    simqvfr::fsr::release12(v, 0);
    simqvfr::fsr::collect12(simqvfr::fsr::kRetireFrames12);
    fsr_sign_checks(dev.Get());
}

}  // namespace mv12test
