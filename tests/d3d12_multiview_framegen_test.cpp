// Offline check of frame generation's inputs from the D3D12 multi-view service (engine/d3d12_multiview_framegen_logic.h,
// SqvfrD3D12MultiView::framegen_view): the jitter as the content's shift (each eye's own drawn offsets, ACE's numbers),
// the depth terms from a projection's z and w rows, a copy paired with the focus image of its frame (fresh once), a
// reset focus view never fresh, and an eye's default input base. Each rung prints its verdict line and a control.
#include <cmath>
#include <cstdio>

#include "engine/d3d12_multiview_framegen_logic.h"
#include "engine/d3d12_multiview_logic.h"
#include "test_util.h"

namespace mv = simqvfr::mv12;

namespace {

void jitter_checks() {
    // ACE (ace-framegen1): NGX told -0.375, -0.0556 for eye 0; ACE draws half its x and the content moves against the
    // sample: content 0.1875, 0.0556 eye px. Drawn offsets of a 2076 x 1667 eye that carry that: x NDC 0.1875 / (W/2),
    // y NDC -0.0556 / (H/2) (y up), around each eye's static asymmetry. The right eye's y runs the other way.
    const float W = 2076, H = 1667;
    const float jx[4] = {0.1875f, -0.125f, 0.3125f, -0.375f}, jy[4] = {0.0556f, -0.1111f, 0.1667f, -0.1112f};
    const float staticX[2] = {-0.08f, 0.08f}, staticY = 0.012f;
    mv::OffsetJitter own[2];
    mv::OffsetJitter shared;  // (the focus_aa rule: y the mean of both eyes)
    for (uint64_t f = 1; f <= 16; ++f) {
        const int k = static_cast<int>((f - 1) % 4);
        const float nx = jx[k] / (W * 0.5f), ny = -jy[k] / (H * 0.5f);
        const float left[2] = {staticX[0] + nx, staticY + ny}, right[2] = {staticX[1] + nx, staticY - ny};
        own[0].add(f, left[0], right[0], left[1]);
        own[1].add(f, left[0], right[0], right[1]);
        shared.add(f, left[0], right[0], (left[1] + right[1]) * 0.5f);
    }
    const float one[2] = {1, 1};
    float j0[2], j1[2], js[2], px0[2], px1[2], pxs[2];
    const bool ok0 = own[0].ndc(13, j0), ok1 = own[1].ndc(13, j1), oks = shared.ndc(13, js);
    mv::fg_content_px(j0, W, H, one, px0);
    mv::fg_content_px(j1, W, H, one, px1);
    mv::fg_content_px(js, W, H, one, pxs);
    // frame 13 is phase 0: eye 0 content 0.1875, 0.0556; the right eye's y the other way
    const bool pass = ok0 && ok1 && close_to(px0[0], 0.1875, 1e-3) && close_to(px0[1], 0.0556, 1e-3) &&
                      close_to(px1[0], 0.1875, 1e-3) && close_to(px1[1], -0.0556, 1e-3);
    std::printf(
        "ace gate p1-jitter: eye0=%.4f,%.4f eye1=%.4f,%.4f (NGX -0.375,-0.0556 -> content 0.1875,0.0556) -> %s\n",
        px0[0], px0[1], px1[0], px1[1], pass ? "PASS" : "CHECK (the content's shift off ACE's numbers)");
    check(pass,
          "jitter: each eye's drawn offsets give the content's shift ACE's NGX numbers say, the right eye's y "
          "the other way");
    // Control: focus_aa's shared y (the mean of both eyes) loses a y that runs the other way in the right eye.
    const bool control = oks && close_to(pxs[1], 0.0556, 1e-3);
    std::printf("ace gate p1-jitter control: shared-y=%.4f,%.4f -> %s\n", pxs[0], pxs[1],
                control ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!control, "jitter control: the eyes' shared y cancels a flipped right eye (why each eye reads its own)");
    // Drawn minus plain (focus_aa's jitter_of): a game that jitters both projections shows no jitter there.
    mv::JitterRows rows{};
    const float w[4] = {0, 0, -1, 0};
    for (int i = 0; i < 4; ++i) rows.drawn[2][i] = rows.plain[2][i] = w[i];
    rows.drawn[0][2] = rows.plain[0][2] = -(staticX[0] + jx[0] / (W * 0.5f));
    float dp[2], residual;
    const bool same = mv::jitter_of(rows, W, H, dp, residual) && dp[0] == 0 && dp[1] == 0;
    std::printf("ace gate p1-jitter drawn-plain: %.4f,%.4f -> %s\n", dp[0], dp[1],
                same ? "FAIL as it must (both projections jittered: the drawn offsets are the source)" : "CHECK");
    check(same, "jitter: drawn minus plain reads 0 where the game jitters both projections");
}

void depth_checks() {
    // A reversed infinite projection, near 0.1: z row (0, 0, 0, 0.1), w row (0, 0, -1, 0): depth = 0 + 0.1 / d.
    const float zInf[4] = {0, 0, 0, 0.1f}, w[4] = {0, 0, -1, 0};
    double t0 = -1, t1 = -1, r = 1;
    const bool inf = mv::fg_depth_terms(zInf, w, t0, t1, &r);
    // A reversed finite one, near 0.1, far 10000 (right-handed: w = -z): z' = n/(f-n) z + f n/(f-n).
    const double n = 0.1, fa = 10000;
    const float zFin[4] = {0, 0, static_cast<float>(n / (fa - n)), static_cast<float>(fa * n / (fa - n))};
    double u0 = 0, u1 = 0;
    const bool fin = mv::fg_depth_terms(zFin, w, u0, u1);
    // at a distance of 25 m: the projection's own depth against the terms'
    const double d = 25, viewZ = -d;
    const double projected = (zFin[2] * viewZ + zFin[3]) / (w[2] * viewZ), fromTerms = u0 + u1 / d;
    const bool pass = inf && close_to(t0, 0, 1e-9) && close_to(t1, 0.1, 1e-7) && fin &&
                      close_to(projected, fromTerms, 1e-6) && close_to(u0, -zFin[2], 1e-9) &&
                      close_to(u1, zFin[3], 1e-6);
    std::printf(
        "ace gate p1-depth: infinite t0=%.6g t1=%.6g; finite t0=%.6g t1=%.6g (depth at 25 m %.6g vs %.6g) -> %s\n", t0,
        t1, u0, u1, projected, fromTerms, pass ? "PASS" : "CHECK (terms off the projection)");
    check(pass, "depth terms: t0 = -P[2][2], t1 = P[3][2] from the z and w rows; the projection's own depth matches");
    // Control: a z row that isn't a multiple of w plus a constant (a skewed row) is refused, never guessed.
    const float zBad[4] = {0.3f, 0, 0, 0.1f};
    double b0 = 0, b1 = 0;
    const bool bad = mv::fg_depth_terms(zBad, w, b0, b1);
    std::printf("ace gate p1-depth control: skewed z row -> %s\n",
                bad ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!bad, "depth terms control: a z row with an x term is refused (no depth handed, no near plane assumed)");
    const int rows[3] = {40, 41, 43}, gap[3] = {40, 41, 44};
    check(mv::fg_z_row(rows) == 42 && mv::fg_z_row(gap) == -1,
          "depth terms: the z row is the one between y and w when they are two apart, else not known");
}

void pairing_checks() {
    // Ring of 3: frames 10, 11 (copied), 12 (copied ahead of the image). The focus image handed was drawn in 11.
    mv::FgTag ring[3];
    ring[0] = {true, 10, 4, false};
    ring[1] = {true, 11, 5, false};
    ring[2] = {true, 12, 6, false};
    int index = -1;
    const mv::FgWhy first = mv::fg_pick(ring, 3, 11, 4, index);
    const bool pass = first == mv::kFgFresh && index == 1;
    std::printf("ace gate p1-pairing: image frame 11 -> entry %d (frame %llu) %s -> %s\n", index,
                index >= 0 ? static_cast<unsigned long long>(ring[index].frame) : 0ull, mv::fg_why_name(first),
                pass ? "PASS" : "CHECK (not the image's frame, or not fresh)");
    check(pass, "pairing: the copy of the image's frame is handed fresh, not the newest");
    // Control: handed once, the same frame again is not fresh (no new frame since).
    const mv::FgWhy again = mv::fg_pick(ring, 3, 11, 5, index);
    std::printf("ace gate p1-pairing control: same frame again -> %s -> %s\n", mv::fg_why_name(again),
                again == mv::kFgFresh ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(again == mv::kFgHandedAlready, "pairing control: a frame handed already is not fresh again");
    const mv::FgWhy other = mv::fg_pick(ring, 3, 13, 6, index);
    check(other == mv::kFgOtherFrame && index == 2, "pairing: no copy of the image's frame: the newest, not fresh");
    const mv::FgWhy noImage = mv::fg_pick(ring, 3, 0, 0, index);
    check(noImage == mv::kFgNoImage && index == 2, "pairing: no focus image yet: not fresh");
    mv::FgTag none[3];
    check(mv::fg_pick(none, 3, 11, 0, index) == mv::kFgNoEntry && index == -1, "pairing: nothing copied: nothing");
    // A focus view whose history was reset (a box jump: its vectors don't end in the previous box) is never fresh.
    ring[1].reset = true;
    const mv::FgWhy reset = mv::fg_pick(ring, 3, 11, 4, index);
    std::printf("ace gate p1-reset: reset entry of the image's frame -> %s -> %s\n", mv::fg_why_name(reset),
                reset == mv::kFgReset ? "PASS" : "CHECK (a reset handed fresh)");
    check(reset == mv::kFgReset, "reset: a focus view's reset history is not fresh");
}

void base_checks() {
    check(mv::fg_default_base_x(1, 4152, 2076) == 2076 && mv::fg_default_base_x(0, 4152, 2076) == 0 &&
              mv::fg_default_base_x(1, 2076, 2076) == 0,
          "bases: the right eye at x = eye width in a double-wide texture, 0 in its own");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    jitter_checks();
    depth_checks();
    pairing_checks();
    base_checks();
    return test_result();
}
