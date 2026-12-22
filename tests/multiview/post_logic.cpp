// The pure parts of the post chain (F1b stage 1).
#include "multiview/post_logic.h"

namespace mv12test {

// ---- F1b stage 1 (post): the pure parts ----

void post_logic_checks() {
    // Dispatch cuts: ACE's 519x209 at 8x8 over 4152x1667 (a thread a pixel); 65x27 at 8x8 (8 pixels a thread each
    // way); ACE's 65x53 (8 pixels a thread across, 4 down: one eye at 4 each way fits it better: refused); one eye at a
    // thread a pixel (260x209); one eye at 8 pixels a thread (33x27: the atlas at 16 across, 8 down: refused).
    const uint32_t eight[3] = {8, 8, 1};
    mv::DispatchCut cut;
    const uint32_t full[3] = {519, 209, 1}, coarse[3] = {65, 27, 1}, ace65[3] = {65, 53, 1}, eye[3] = {260, 209, 1},
                   eye8[3] = {33, 27, 1};
    const bool a = mv::dispatch_cut(full, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.groups[0] == 350 &&
                   cut.groups[1] == 138 && cut.groups[2] == 1 && cut.perThread[0] == 1;
    const bool b = mv::dispatch_cut(coarse, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.perThread[0] == 8 &&
                   cut.perThread[1] == 8 && cut.groups[0] == 44 && cut.groups[1] == 18;
    const bool refused = !mv::dispatch_cut(eye, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.why;
    const bool refused8 = !mv::dispatch_cut(eye8, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.why;
    const bool refused65 = !mv::dispatch_cut(ace65, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.why;
    const uint32_t zero[3] = {0, 8, 1};
    const bool noThreads = !mv::dispatch_cut(full, zero, 4152, 1667, 2 * 1400, 1100, cut);
    check(a && b && refused && refused8 && refused65 && noThreads,
          "post: dispatch cuts by numthreads (a thread a pixel; 8 pixels a thread each way); per-eye dispatches at 1 "
          "and 8 pixels a thread refused, and one that fits an eye better than the atlas");
    // Control: the per-eye dispatch at 8 pixels a thread, taken as the atlas at 16 (the old rule), covers 2112 of the
    // focus views' 2800 pixels: half done, the other eye's constants.
    const uint64_t covered = 33ull * 8 * 8;
    std::printf(
        "d3d12 multiview gate F1b post cut: full=%ux%u coarse=%ux%u eye_refused=%d eye8_refused=%d "
        "ace65_refused=%d -> %s\n",
        350u, 138u, 44u, 18u, refused ? 1 : 0, refused8 ? 1 : 0, refused65 ? 1 : 0,
        a && b && refused && refused8 && refused65 && noThreads ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate F1b post cut control: the 8-pixel per-eye dispatch taken as the atlas covers %llu of "
        "2800 focus pixels -> %s\n",
        static_cast<unsigned long long>(covered), covered < 2800 ? "FAIL as it must" : "CHECK");
    // Veils: half to 1/32 of the atlas (either rounding), a per-eye texture and the atlas itself aren't.
    check(mv::veil_level(2076, 834, 4152, 1667) == 1 && mv::veil_level(2076, 833, 4152, 1667) == 1 &&
              mv::veil_level(519, 209, 4152, 1667) == 3 && mv::veil_level(2076, 1667, 4152, 1667) == 0 &&
              mv::veil_level(4152, 1667, 4152, 1667) == 0 && mv::veil_level(1, 1, 4152, 1667) == 0,
          "post: veils are the atlas at 1/2^k each way, not a per-eye texture or the atlas");
#include "multiview/post_logic_views_freshness.inl"
#include "multiview/post_logic_display_msaa.inl"
    // The resolve's constants for a focus view: a focus pixel's position rebuilt with the patched inverse is the point
    // the eye shows at the box's place; projected by the patched previous block it lands where last frame's box (moved)
    // shows that point. Control: the game's constants as they are (the eye's) put the history elsewhere.
    {
        // A camera (column-major registers: register k is column k): an off-centre perspective, depth 0..1.
        float vp[4][4] = {}, inv[4][4] = {};
        const float sx = 0.8f, sy = 0.9f, ox = 0.05f, oy = -0.03f, n = 0.1f, f = 100.0f;
        // clip = (sx x + ox z, sy y + oy z, (z f - n f) / (f - n), z) for view (x, y, z): columns
        vp[0][0] = sx;
        vp[1][1] = sy;
        vp[2][0] = ox;
        vp[2][1] = oy;
        vp[2][2] = f / (f - n);
        vp[2][3] = 1;
        vp[3][2] = -n * f / (f - n);
        // its inverse (clip with w 1 -> view, homogeneous)
        const float A = f / (f - n), B = -n * f / (f - n);
        // z_view = B / (d - A); x = (ndc_x - ox) z / sx ... as a homogeneous column map: w' = (d - A) / B
        inv[0][0] = 1 / sx;
        inv[1][1] = 1 / sy;
        inv[3][2] = 1;
        inv[2][3] = 1 / B;
        inv[3][3] = -A / B;
        inv[3][0] = -ox / sx;
        inv[3][1] = -oy / sy;
        const auto mul = [](const float (&m)[4][4], const float (&v)[4], float (&o)[4]) {
            for (int r = 0; r < 4; ++r) o[r] = m[0][r] * v[0] + m[1][r] * v[1] + m[2][r] * v[2] + m[3][r] * v[3];
        };
        const uint32_t fw = 640, fh = 512;
        const float cur[4] = {2.5f, 2.2f, -0.4f, 0.3f}, was[4] = {2.5f, 2.2f, -0.43f, 0.28f};
        float regs[24][4] = {};
        const int R = 20, I = 4, P = 12;
        regs[R][0] = 2076;  // (the right eye's viewport as the game set it)
        regs[R][2] = 2076;
        regs[R][3] = 1667;
        std::memcpy(regs[I], inv, sizeof(inv));
        std::memcpy(regs[P], vp, sizeof(vp));  // (a still camera: the previous projection is the current)
        float game[24][4];
        std::memcpy(game, regs, sizeof(regs));
        mv::msaa_focus_constants(regs, R, I, P, true, 1, fw, fh, cur, was, false);
        // The shader's own math (family A's): uv over its viewport, NDC y up, the depth at the pixel.
        const auto history_at = [&](float (*r)[4], float px, float py, float d, float (&out)[2]) {
            const float u = (px + 0.5f) / r[R][2], v = (py + 0.5f) / r[R][3];
            const float in[4] = {u * 2 - 1, (1 - v) * 2 - 1, d, 1};
            float m[4][4], q[4][4], wp[4], pp[4];
            std::memcpy(m, r[I], sizeof(m));
            std::memcpy(q, r[P], sizeof(q));
            mul(m, in, wp);
            const float w3[4] = {wp[0] / wp[3], wp[1] / wp[3], wp[2] / wp[3], 1};
            mul(q, w3, pp);
            out[0] = r[R][0] - 0.5f + (pp[0] / pp[3] * 0.5f + 0.5f) * r[R][2];
            out[1] = r[R][1] - 0.5f + (0.5f - pp[1] / pp[3] * 0.5f) * r[R][3];
        };
        int wrong = 0, wrongControl = 0;
        double worst = 0;
        for (int i = 0; i < 64; ++i) {
            const float px = static_cast<float>((i * 37) % fw), py = static_cast<float>((i * 53) % fh),
                        d = 0.3f + 0.01f * (i % 50);
            // Expected: the eye NDC the focus pixel shows, then last frame's focus NDC of that same eye NDC.
            const float fx = (px + 0.5f) / fw * 2 - 1, fy = (1 - (py + 0.5f) / fh) * 2 - 1;
            const float ex = (fx - cur[2]) / cur[0], ey = (fy - cur[3]) / cur[1];
            const float wx = was[0] * ex + was[2], wy = was[1] * ey + was[3];
            const float want[2] = {fw - 0.5f + (wx * 0.5f + 0.5f) * fw, -0.5f + (0.5f - wy * 0.5f) * fh};
            float got[2], ctl[2];
            history_at(regs, px, py, d, got);
            float gameAtFocus[24][4];
            std::memcpy(gameAtFocus, game, sizeof(game));
            gameAtFocus[R][0] = static_cast<float>(fw);  // (the control: only the viewport moved)
            gameAtFocus[R][2] = static_cast<float>(fw);
            gameAtFocus[R][3] = static_cast<float>(fh);
            history_at(gameAtFocus, px, py, d, ctl);
            const double e = std::max(std::fabs(got[0] - want[0]), std::fabs(got[1] - want[1]));
            worst = std::max(worst, e);
            wrong += e > 0.01 ? 1 : 0;
            wrongControl += std::max(std::fabs(ctl[0] - want[0]), std::fabs(ctl[1] - want[1])) > 0.5f ? 1 : 0;
        }
        float reset[24][4];
        std::memcpy(reset, game, sizeof(game));
        mv::msaa_focus_constants(reset, R, I, P, true, 0, fw, fh, cur, was, true);
        const bool resetOk = reset[P][3] == 0 && reset[P + 1][3] == 0 && reset[P + 2][3] == 0 && reset[P + 3][3] == 0 &&
                             reset[R][0] == 0;
        const bool ok = wrong == 0 && resetOk;
        std::printf(
            "d3d12 multiview gate msaa focus constants: 64 focus pixels, history where last frame's box shows them: "
            "wrong=%d worst=%.4f px, reset w=0 %d -> %s\n",
            wrong, worst, resetOk ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate msaa focus constants control: the eye's blocks with the focus viewport, %d of 64 "
            "off by > 0.5 px -> %s\n",
            wrongControl, wrongControl > 48 ? "FAIL as it must" : "CHECK");
        check(ok && wrongControl > 48,
              "msaa: the patched constants rebuild the point the focus pixel shows and project it into last frame's "
              "box; the eye's constants don't");
    }
}

}  // namespace mv12test
