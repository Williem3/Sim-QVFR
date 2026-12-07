// Sim-QVFR's DLSS on ACC's focus views in four views (games/acc/views_map.h focus_render_rects, views.cpp focus_render):
// every periphery x focus box x focus density (up to 400%) x focus mode, on headsets from small to large, with ACC's
// family at 1.0 (our DLAA answer) and at 0.667 (its own Quality mode), gives valid rects: both views one size, even,
// never empty, never larger than UE's own, inside UE's rect (so inside the scene targets UE made), the right view clear
// of the left one, and at the mode's share of the output where UE's rect allows it. Bad inputs are refused, whole.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "games/acc/periphery_dlaa.h"
#include "games/acc/view_share.h"
#include "games/acc/views_map.h"

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

struct Tally {
    long cases = 0, written = 0, unchanged = 0, refused = 0, bad = 0, offMode = 0, wide8k = 0;
};

// UE 4.26's downscaled rect: the place and the size each scaled and rounded up (run 2 at 0.667: the right eye's output
// at 1037 of 1037 wide -> 692,0 - 1384,556; the right focus view's at 1942 of 1941 -> 1296,556 - 2591,1596).
void ue_rect(const acc::PassRect& r, double family, int (&out)[4]) {
    out[0] = static_cast<int>(std::ceil(r.x * family - 1e-9));
    out[1] = static_cast<int>(std::ceil(r.y * family - 1e-9));
    out[2] = out[0] + static_cast<int>(std::ceil(r.width * family));
    out[3] = out[1] + static_cast<int>(std::ceil(r.height * family));
}

void one(const simqvfr::Views4Layout& l, int tw, int th, double family, double mode, Tally& t) {
    int ue[2][4], output[2][4], out[2][4], eye[4];
    for (int v = 0; v < 2; ++v) {
        const acc::PassRect r = acc::pass_rect(l, acc::kPassLeftSide + v, tw, th);
        ue_rect(r, family, ue[v]);
        output[v][0] = r.x;
        output[v][1] = r.y;
        output[v][2] = r.width;
        output[v][3] = r.height;
    }
    ue_rect(acc::pass_rect(l, acc::kPassRight, tw, th), family, eye);
    const char* why = nullptr;
    const acc::FocusRender a = acc::focus_render_rects(ue, output, mode, out, &why);
    ++t.cases;
    t.wide8k += output[0][2] > 8192 ? 1 : 0;
    if (a == acc::FocusRender::Refused) {
        if (t.refused++ < 5)
            std::printf("     refused: %s (target %dx%d, mode %.2f, family %.3f)\n", why, tw, th, mode, family);
        return;
    }
    (a == acc::FocusRender::Written ? t.written : t.unchanged)++;
    bool ok = true;
    const int w = out[0][2] - out[0][0], h = out[0][3] - out[0][1];
    for (int v = 0; v < 2; ++v) {
        const int vw = out[v][2] - out[v][0], vh = out[v][3] - out[v][1];
        ok = ok && vw == w && vh == h && vw > 0 && vh > 0;                              // one size, never empty
        ok = ok && out[v][0] == ue[v][0] && out[v][1] == ue[v][1];                     // UE's top-left
        ok = ok && out[v][2] <= ue[v][2] && out[v][3] <= ue[v][3];                     // never past UE's rect
        ok = ok && out[v][1] >= eye[3];                                                // below the eyes' rows
        ok = ok && out[v][2] <= tw && out[v][3] <= th;                                 // inside the target
    }
    ok = ok && out[1][0] >= out[0][2];  // the right view clear of the left one
    // Our sizes even (an axis left at UE's own size keeps it)
    ok = ok && (w % 2 == 0 || w == std::min(ue[0][2] - ue[0][0], ue[1][2] - ue[1][0])) &&
         (h % 2 == 0 || h == std::min(ue[0][3] - ue[0][1], ue[1][3] - ue[1][1]));
    // At the mode's share where UE's rect allows it (within the rounding to even), else UE's own (never larger)
    const int ueW = std::min(ue[0][2] - ue[0][0], ue[1][2] - ue[1][0]), ueH = std::min(ue[0][3] - ue[0][1], ue[1][3] - ue[1][1]);
    const double wantW = std::min<double>(ueW, std::max<double>(std::min(acc::kFocusRenderMin, ueW), output[0][2] * mode));
    const double wantH = std::min<double>(ueH, std::max<double>(std::min(acc::kFocusRenderMin, ueH), output[0][3] * mode));
    if (mode < 0.999 && (std::fabs(w - wantW) > 2.0 || std::fabs(h - wantH) > 2.0))
        ++t.offMode;
    if (mode >= 0.999)
        ok = ok && a == acc::FocusRender::Unchanged;
    if (!ok && t.bad++ < 5)
        std::printf("     bad: %dx%d at %d,%d / %d,%d for UE %d,%d-%d,%d / %d,%d-%d,%d, output %dx%d (mode %.2f, family "
                    "%.3f, target %dx%d)\n", w, h, out[0][0], out[0][1], out[1][0], out[1][1], ue[0][0], ue[0][1], ue[0][2],
                    ue[0][3], ue[1][0], ue[1][1], ue[1][2], ue[1][3], output[0][2], output[0][3], mode, family, tw, th);
}

void refusals() {
    int ue[2][4] = {{0, 833, 1941, 2392}, {1941, 833, 3882, 2392}}, output[2][4] = {{0, 833, 1941, 1559}, {1941, 833, 1941, 1559}};
    int out[2][4];
    check(acc::focus_render_rects(ue, output, 0.667, out) == acc::FocusRender::Written && out[0][2] == 1294 &&
              out[0][3] == 833 + 1040 && out[1][0] == 1941 && out[1][2] == 1941 + 1294,
          "the run-2 focus pair at Quality: 1294x1040 at each view's own top-left");
    check(acc::focus_render_rects(ue, output, 1.0, out) == acc::FocusRender::Unchanged && out[1][2] == 3882,
          "DLAA (1.0): UE's rects unchanged");
    int empty[2][4] = {{0, 833, 0, 2392}, {1941, 833, 3882, 2392}};
    check(acc::focus_render_rects(empty, output, 0.5, out) == acc::FocusRender::Refused && out[0][2] == 0 &&
              out[1][2] == 3882, "an empty rect from UE: refused, both views left as UE has them");
    int unknown[2][4] = {{0, 833, 1941, 1559}, {1941, 833, 0, 0}};
    check(acc::focus_render_rects(ue, unknown, 0.5, out) == acc::FocusRender::Refused, "an unknown output rect: refused");
    int overlap[2][4] = {{0, 833, 1941, 2392}, {1000, 833, 2941, 2392}};
    check(acc::focus_render_rects(overlap, output, 0.5, out) == acc::FocusRender::Refused,
          "the right view starting inside the left: refused");
    check(acc::focus_render_rects(ue, output, 0.0, out) == acc::FocusRender::Refused &&
              acc::focus_render_rects(ue, output, 1.5, out) == acc::FocusRender::Refused &&
              acc::focus_render_rects(ue, output, std::nan(""), out) == acc::FocusRender::Refused,
          "a fraction outside (0, 1]: refused");
    int tiny[2][4] = {{0, 100, 40, 130}, {40, 100, 80, 130}}, tinyOut[2][4] = {{0, 100, 40, 30}, {40, 100, 40, 30}};
    check(acc::focus_render_rects(tiny, tinyOut, 0.5, out) == acc::FocusRender::Unchanged && out[0][2] == 40,
          "views smaller than the floor stay at UE's size");
}

// ACC's features in four views (periphery_dlaa.h): told apart by output size, eyes DLAA with the eye preset, focus
// views super resolution (or DLAA at 1.0) with the focus preset, NGX's default kept at preset 0.
void feature_rules() {
    using acc::DlssFeatureRole;
    const int eye[2] = {1037, 833}, focus[2] = {1941, 1559};
    check(acc::dlss_feature_role(1037, 833, 1037, 833, eye, focus) == DlssFeatureRole::Eye &&
              acc::dlss_feature_role(1294, 1040, 1941, 1559, eye, focus) == DlssFeatureRole::Focus &&
              acc::dlss_feature_role(1000, 833, 1000, 833, eye, focus) == DlssFeatureRole::Unknown &&
              acc::dlss_feature_role(0, 0, 0, 0, eye, focus) == DlssFeatureRole::Unknown,
          "features told apart by their output size");
    const int same[2] = {1037, 833};
    check(acc::dlss_feature_role(1037, 833, 1037, 833, same, same) == DlssFeatureRole::Eye &&
              acc::dlss_feature_role(692, 556, 1037, 833, same, same) == DlssFeatureRole::Focus,
          "eyes and focus views one size: below its output a focus view's, at it an eye's");
    const acc::DlssFeatureMake e = acc::dlss_feature_make(DlssFeatureRole::Eye, 1037, 833, 1037, 833, 11, 13);
    check(e.change && e.dlaa && e.quality == 2 && e.preset == 11, "an eye at its output size: DLAA, the eye preset (K)");
    const acc::DlssFeatureMake f = acc::dlss_feature_make(DlssFeatureRole::Focus, 1294, 1040, 1941, 1559, 11, 13);
    check(f.change && !f.dlaa && f.quality == 2 && f.preset == 13, "a focus view at Quality: super resolution, the focus preset (M)");
    const acc::DlssFeatureMake d = acc::dlss_feature_make(DlssFeatureRole::Focus, 1941, 1559, 1941, 1559, 11, 0);
    check(d.change && d.dlaa && d.preset == 0, "a focus view at DLAA, preset Default: NGX's default kept");
    check(!acc::dlss_feature_make(DlssFeatureRole::Unknown, 692, 556, 1037, 833, 11, 13).change &&
              !acc::dlss_feature_make(DlssFeatureRole::Eye, 2000, 900, 1037, 833, 11, 13).change,
          "unknown views and render above output: left as ACC made them");
}

// The bloom rule (view_share.h bloom_region_rule) on run 2's numbers and the 25%/150% run's, and a texture it doesn't fit.
void bloom_rule() {
    int r[4] = {};
    const int eye0[4] = {0, 0, 692, 556}, focus1[4] = {1296, 556, 1295, 1040};
    check(acc::bloom_region_rule(648, 399, 2591, 1596, eye0, r) && r[0] == 0 && r[1] == 0 && r[2] == 173 && r[3] == 139,
          "run 2: texture 648x399 = union 2591x1596 / 4; view 0's bloom 173x139 at 0,0");
    check(acc::bloom_region_rule(648, 399, 2591, 1596, focus1, r) && r[0] == 324 && r[1] == 139 && r[2] == 324 && r[3] == 260,
          "run 2: the right focus view's bloom at 324,139 324x260 (its place over 4 too)");
    const int eye25[4] = {0, 0, 866, 696};
    check(acc::bloom_region_rule(650, 435, 2598, 1739, eye25, r), "25%/150%: texture 650x435 for a union about 2598x1739");
    check(!acc::bloom_region_rule(648, 399, 3882, 2392, eye0, r), "a texture that isn't the union over 4: refused");
    check(!acc::bloom_region_rule(648, 399, 0, 0, eye0, r), "an unknown union: refused");
    // Four views with ours: UE's union at 1.0 (3882x2392) and its texture 971x598; the focus views drawn smaller
    const int focusSmall[4] = {1941, 833, 1294, 1040};
    check(acc::bloom_region_rule(971, 598, 3882, 2392, focusSmall, r) && r[0] == 485 && r[1] == 208 && r[0] + r[2] <= 971 &&
              r[1] + r[3] <= 598,
          "four views at 1.0: a shrunk focus view's bloom inside the texture");
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int, char**) {
    refusals();
    feature_rules();
    bloom_rule();
    Tally t;
    const double natives[][2] = {{1440, 1600}, {1832, 1920}, {2448, 2448}, {3120, 3120}, {4000, 3600}};
    const double modes[] = {1.0, 0.77, 0.67, 0.58, 0.5};
    for (const auto& n : natives)
        for (int p = 20; p <= 100; p += 10)                    // periphery 20-100%
            for (int bw = 15; bw <= 60; bw += 5)               // the focus box's width
                for (const int bh : {bw, bw * 3 / 4})          // ... and height
                    for (int d = 100; d <= 400; d += 25) {     // focus density 100-400%
                        const double outer = p / 100.0, fx = bw / 100.0 * d / 100.0, fy = bh / 100.0 * d / 100.0;
                        const simqvfr::Views4Layout l = simqvfr::views4_layout(outer, fx, fy);
                        const int tw = 2 * static_cast<int>(std::ceil(n[0] * l.column_eye_width()));
                        const int th = static_cast<int>(std::ceil(n[1] * l.column_eye_height()));
                        for (const double family : {1.0, 0.667})
                            for (const double mode : modes)
                                one(l, tw, th, family, mode, t);
                    }
    std::printf("     %ld cases: %ld written, %ld unchanged, %ld refused, %ld not at the mode's share (UE's rect smaller); "
                "%ld with a focus output over 8192 wide\n", t.cases, t.written, t.unchanged, t.refused, t.offMode, t.wide8k);
    check(t.cases > 100000 && t.written > t.cases / 2, "the sweep reaches the rule (most cases written)");
    check(t.refused == 0, "no layout is refused");
    check(t.offMode == 0, "every written size at the mode's share of the output (or UE's own where that is smaller)");
    check(t.bad == 0, "every answer valid: one size, even, never empty, inside UE's rect and the target, below the eyes, "
                      "the right view clear of the left");
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
