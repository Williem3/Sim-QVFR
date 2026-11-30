// Offline check of the SCS games' own DLSS (games/scssoftware/dlss_chain.h): the game's anti-aliasing chain by its pixel
// shaders' fingerprints; the game's jitter, a 16-frame sequence measured late, predicted and locked, and lost when the
// sequence breaks; the vectors' maths (the TAA's reprojection: a camera standing still moves nothing, one moved sideways
// moves the point by its parallax, the row 8 offset added); the focus view's pixels through its remap and back.
#include <cmath>
#include <cstdio>

#include "engine/dlss_math.h"
#include "games/scssoftware/dlss_chain.h"
#include "test_util.h"

namespace {

namespace dc = scs::dlss_chain;

// The TAA's rows for an eye with these tangents (l, r, d, u): the reprojection the view space's own clip (a camera
// standing still), moved by `dx` metres right in the frame before; the view ray from the same FOV; row 8 `offset`.
void taa_rows(const double (&t)[4], double dx, const double (&offset)[2], float (&rows)[14][4]) {
    for (auto& r : rows)
        r[0] = r[1] = r[2] = r[3] = 0;
    const double l = t[0], r = t[1], d = t[2], u = t[3];
    const double a = 2 / (r - l), c = 2 / (u - d);
    rows[0][0] = static_cast<float>(a);
    rows[0][2] = static_cast<float>((r + l) / (r - l));
    rows[0][3] = static_cast<float>(-dx * a);  // the frame before's camera dx to the right: x' = x - dx
    rows[1][1] = static_cast<float>(c);
    rows[1][2] = static_cast<float>((u + d) / (u - d));
    rows[3][2] = -1;  // w = -z
    rows[8][0] = static_cast<float>(offset[0]);
    rows[8][1] = static_cast<float>(offset[1]);
    rows[13][0] = static_cast<float>(-l);
    rows[13][1] = static_cast<float>(-u);
    rows[13][2] = static_cast<float>(-(r - l));
    rows[13][3] = static_cast<float>(u - d);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // The chain's fingerprints.
    check(dc::role_of(0x6b3e199eb5bb6baaull) == dc::Role::taa && dc::role_of(0xcdeaf248b66070b1ull) == dc::Role::smaaBlend &&
              dc::role_of(0xa7d091c89f069c86ull) == dc::Role::copyIn && dc::role_of(0x62e1d8175f0f9afdull) == dc::Role::copyBack &&
              dc::role_of(0xa3bc67f5019d3ed4ull) == dc::Role::smaaEdges &&
              dc::role_of(0x92e50de7a5210668ull) == dc::Role::smaaWeights &&
              dc::role_of(0x1f2a4a6cbc2b2434ull) == dc::Role::closestDepth,
          "the chain's pixel shaders by their fingerprints");
    check(dc::role_of(0x1234ull) == dc::Role::none, "any other shader: none");

    // The game's jitter: Halton (2, 3) over 16 frames, in NDC of a 2076-pixel-wide corner, each frame measured 2 late.
    {
        dc::JitterTrack j;
        const unsigned w = 5192, h = 4168;
        const auto at = [&](uint64_t f, double& x, double& y) {
            double sx, sy;
            simqvfr::dlss::jitter_pixels(static_cast<unsigned>(f), sx, sy);
            x = 2 * sx / w;
            y = 2 * sy / h;
        };
        bool predictedRight = true;
        for (uint64_t f = 0; f < 80; ++f) {
            double x, y;
            if (f >= 2) {
                at(f - 2, x, y);
                j.measured(f - 2, x, y, w, h);
            }
            double px, py;
            if (j.locked() && j.predict(f, px, py)) {
                at(f, x, y);
                predictedRight = predictedRight && std::fabs(px - x) < 1e-12 && std::fabs(py - y) < 1e-12;
            }
        }
        std::printf("  locked %d, predicted right %d, checks %llu, misses %llu, worst %.4f px\n", j.locked() ? 1 : 0,
                    predictedRight ? 1 : 0, static_cast<unsigned long long>(j.checks()),
                    static_cast<unsigned long long>(j.misses()), j.worst_px());
        check(j.locked() && predictedRight && j.misses() == 0, "a 16-frame jitter: locked, each frame predicted exactly");
        check(j.spread_x() * w / 2 > 0.4 && j.spread_y() * h / 2 > 0.4, "its spread: about half a pixel each way");
        // The sequence breaks (a frame the game drew twice): lost after 3 misses.
        for (uint64_t f = 80; f < 90; ++f) {
            double x, y;
            at(f + 5, x, y);
            j.measured(f, x, y, w, h);
        }
        check(!j.locked() && j.misses() >= 3, "the sequence broken: no longer locked");
        dc::JitterTrack still;
        for (uint64_t f = 0; f < 40; ++f)
            still.measured(f, 0.0001, -0.0002, w, h);
        check(still.locked() && still.spread_x() < 1e-12 && still.spread_y() < 1e-12,
              "no jitter in the game's projection: locked on a constant, no spread");
    }

    // The vectors: the TAA's reprojection.
    {
        const double t[4] = {-1.019, 1.4322, -0.9843, 0.9843};  // a right eye's tangents
        const double none[2] = {0, 0};
        float rows[14][4];
        taa_rows(t, 0, none, rows);
        bool still = true;
        for (double u : {0.1, 0.5, 0.83})
            for (double v : {0.2, 0.5, 0.9}) {
                double bu = 0, bv = 0;
                still = still && dc::world_before(rows, u, v, 12.5, true, bu, bv) && std::fabs(bu - u) < 1e-6 &&
                        std::fabs(bv - v) < 1e-6;
            }
        check(still, "a camera standing still: every point where it was");
        taa_rows(t, 0.1, none, rows);
        double bu = 0, bv = 0;
        const bool ok = dc::world_before(rows, 0.5, 0.5, 10, true, bu, bv);
        const double expected = -0.1 * (2 / (t[1] - t[0])) / 10 * 0.5;  // ndc shift / 2 in uv
        check(ok && std::fabs((bu - 0.5) - expected) < 1e-6 && std::fabs(bv - 0.5) < 1e-6,
              "the camera 10 cm to the right the frame before: a point 10 m ahead was further left by its parallax");
        const double offset[2] = {0.001, -0.002};
        taa_rows(t, 0, offset, rows);
        double ku = 0, kv = 0, nu = 0, nv = 0;
        dc::world_before(rows, 0.3, 0.6, 50, true, ku, kv);
        dc::world_before(rows, 0.3, 0.6, 50, false, nu, nv);
        check(std::fabs(ku - nu - 0.001) < 1e-6 && std::fabs(kv - nv + 0.002) < 1e-6, "the TAA's row 8 offset: added as it adds it");
    }

    // The focus view's pixels through its remap (a box 25% of the eye's screen at 0.4, 0.3) and back.
    {
        const double bx = 0.25, by = 0.25, box[2] = {0.4, 0.3};
        const double remap[4] = {1 / bx, (1 - 2 * box[0] - bx) / bx, 1 / by, (2 * box[1] + by - 1) / by};
        double eu = 0, ev = 0, fu = 0, fv = 0;
        dc::focus_to_eye(remap, 0, 0, eu, ev);
        check(std::fabs(eu - box[0]) < 1e-9 && std::fabs(ev - box[1]) < 1e-9, "the focus view's top-left: the box's on the eye");
        dc::focus_to_eye(remap, 0.37, 0.81, eu, ev);
        dc::eye_to_focus(remap, eu, ev, fu, fv);
        check(std::fabs(fu - 0.37) < 1e-9 && std::fabs(fv - 0.81) < 1e-9, "and back");
    }
    // The game's encoding around its TAA: round trip, and what skipping its decode did (the run of 2026-11-30 14:00).
    {
        bool trip = true;
        for (double c : {0.0, 0.01, 1.0, 37.5, 400.0})
            trip = trip && close_to(dc::game_decompress(dc::game_compress(c, 0.02), 0.02), c, 1e-9 * (1 + c));
        check(trip, "the game's compress / decompress: a round trip");
        check(dc::game_compress(50, 0.02) < 1 && dc::game_compress(1e9, 0.02) < 1, "compressed: always under 1");
        check(dc::game_compress(50, 0.02) / 50 < 0.02, "a mid-grey read compressed as the scene: under 2% of itself (near black)");
    }
    // Super resolution on the focus view: its drawn size per mode (ATS's 5192 x 4168 eye, a 25% box at 150% density:
    // 1947 x 1563 full), and the game's jitter in the drawn view's pixels.
    {
        const double sx = 0.25 * 1.5, sy = 0.25 * 1.5;
        check(dc::focus_side_px(sx, 5192, 1.0) == 1947 && dc::focus_side_px(sy, 4168, 1.0) == 1563, "DLAA: the full size");
        check(dc::focus_side_px(sx, 5192, 0.77) == 1499 && dc::focus_side_px(sy, 4168, 0.77) == 1204, "ultra quality: 77%");
        check(dc::focus_side_px(sx, 5192, 0.67) == 1304 && dc::focus_side_px(sx, 5192, 0.58) == 1129, "quality, balanced");
        check(dc::focus_side_px(sx, 5192, 0.5) == 974 && dc::focus_side_px(sy, 4168, 0.5) == 782, "performance: half");
        check(dc::focus_side_px(0.0001, 100, 0.33) == 1, "at least a pixel");
        check(dc::focus_side_px(sx, 5192, 1.5) == 1947, "no scale above 1");
        // ndc 0.001 of the eye through a 25% box's remap (x4) over 974 drawn px: 0.001 * 4 * 974 / 2 = 1.948 px; y down.
        check(close_to(dc::focus_jitter_px(0.001, 4.0, 974, false), 1.948, 1e-9), "the focus view's jitter: x, drawn pixels");
        check(close_to(dc::focus_jitter_px(0.001, 4.0, 782, true), -1.564, 1e-9), "and y, down");
        check(close_to(dc::focus_jitter_px(0.001, 4.0, 1947, false) / dc::focus_jitter_px(0.001, 4.0, 974, false), 1947.0 / 974,
                       1e-12),
              "the same jitter in fewer pixels when drawn smaller");
    }
    return test_result();
}
