// Offline check of the maths behind the DLAA inputs (engine/dlss_math.h), as LMU has them: the jitter put into the
// located FOV moves the image by the pixels asked, and depth reprojection gives a still world's motion vectors, with the
// eye's and the focus view's jitter taken out. The projection is LMU's (tests/lmu_focus_test.cpp; docs/recon-lmu.md A2).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "engine/dlss_math.h"
#include "games/lmu/view_pair.h"
#include "quad/offaxis_focus.h"
#include "test_util.h"

namespace {

using namespace simqvfr::dlss;

// LMU's eye projection from the view's tangents (left-handed, row vectors, w = z).
M4 projection_of(const Tangents& t, double n, double f) {
    M4 m{};
    m[0] = 2 / (t.right - t.left);
    m[5] = 2 / (t.up - t.down);
    m[8] = -(t.right + t.left) / (t.right - t.left);
    m[9] = -(t.up + t.down) / (t.up - t.down);
    m[10] = f / (f - n);
    m[11] = 1;
    m[14] = -n * f / (f - n);
    return m;
}

// A view matrix: the camera at (x, y, z) turned by `yaw` about the up axis (world -> view, row vectors).
M4 view_of(double x, double y, double z, double yaw) {
    const double c = std::cos(yaw), s = std::sin(yaw);
    const M4 world = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, x, y, z, 1};  // the camera's world matrix
    M4 view;
    invert(world, view);
    return view;
}

struct Pixel {
    double x = 0, y = 0, depth = 0;
};

// A world point through a view x projection into a width x height image.
Pixel pixel_of(const M4& vp, unsigned w, unsigned h, double wx, double wy, double wz) {
    const double cx = wx * vp[0] + wy * vp[4] + wz * vp[8] + vp[12], cy = wx * vp[1] + wy * vp[5] + wz * vp[9] + vp[13];
    const double cz = wx * vp[2] + wy * vp[6] + wz * vp[10] + vp[14], cw = wx * vp[3] + wy * vp[7] + wz * vp[11] + vp[15];
    return {(cx / cw * 0.5 + 0.5) * w, (0.5 - cy / cw * 0.5) * h, cz / cw};
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const unsigned W = 1600, H = 1280;
    const Tangents fov{std::tan(-0.9512), std::tan(0.8814), std::tan(-0.8290), std::tan(0.8290)};
    const M4 p = projection_of(fov, 0.05, 20000);
    check(projection(p), "LMU's projection has the shape expected");
    check(rigid(view_of(120, 3, -45, 0.4)) && !rigid(p), "a view matrix is rigid, a projection isn't");

    M4 inverse;
    check(invert(mul(view_of(1, 2, 3, 0.7), p), inverse), "a view x projection inverts");
    const M4 one = mul(mul(view_of(1, 2, 3, 0.7), p), inverse);
    bool unit = true;
    for (int i = 0; i < 16; ++i)
        unit = unit && close_to(one[i], i % 5 == 0 ? 1 : 0, 1e-9);
    check(unit, "the inverse times the matrix is the identity");

    // The jitter sequence stays inside the pixel and averages out.
    double sumX = 0, sumY = 0;
    bool inside = true;
    for (unsigned n = 0; n < kJitterPhases; ++n) {
        double x, y;
        jitter_pixels(n, x, y);
        inside = inside && x >= -0.5 && x < 0.5 && y >= -0.5 && y < 0.5;
        sumX += x;
        sumY += y;
    }
    check(inside, "every jitter phase is within half a pixel");
    check(std::fabs(sumX / kJitterPhases) < 0.05 && std::fabs(sumY / kJitterPhases) < 0.05, "the phases average to the centre");

    // Super resolution: more phases the smaller the render, NVIDIA's 8 x ratio^2; the render sizes rounded.
    check(jitter_phases(1.0) == 16 && jitter_phases(0.77) == 16 && jitter_phases(0.67) == 18 &&
              jitter_phases(0.58) == 24 && jitter_phases(0.5) == 32 && jitter_phases(0.0) == 16,
          "the jitter phases follow the render scale (16 at DLAA and ultra quality, 32 at performance)");
    double sx32 = 0, sy32 = 0;
    bool inside32 = true;
    for (unsigned n = 0; n < 32; ++n) {
        double x, y;
        jitter_pixels(n, x, y, 32);
        inside32 = inside32 && x >= -0.5 && x < 0.5 && y >= -0.5 && y < 0.5;
        sx32 += x;
        sy32 += y;
    }
    check(inside32 && std::fabs(sx32 / 32) < 0.03 && std::fabs(sy32 / 32) < 0.03, "32 phases stay inside and average out");
    // Presets from the ini: a letter (either case) or NGX's number; empty, junk or out of range: the fallback.
    check(preset_from_text(L"F", -1) == 6 && preset_from_text(L" k", -1) == 11 && preset_from_text(L"M", -1) == 13 &&
              preset_from_text(L"11", -1) == 11 && preset_from_text(L"0", -1) == 0 && preset_from_text(L"", -1) == -1 &&
              preset_from_text(nullptr, 0) == 0 && preset_from_text(L"FK", -1) == -1 && preset_from_text(L"16", -1) == -1 &&
              preset_from_text(L"Z", 0) == 0,
          "presets read as a letter or a number, anything else as the fallback");
    check(std::strcmp(preset_name(0), "default") == 0 && std::strcmp(preset_name(6), "F") == 0 &&
              std::strcmp(preset_name(13), "M") == 0 && std::strcmp(preset_name(-1), "?") == 0,
          "presets named by their letter, 0 as NGX's default");
    check(render_size(1000, 1.0) == 1000 && render_size(1000, 0.5) == 500 && render_size(1001, 0.5) == 501 &&
              render_size(1517, 0.67) == 1016 && render_size(1, 0.33) == 1 && render_size(800, 1.2) == 800,
          "the render size is the output's times the scale, rounded, within 1..output");
    {  // AMD FSR's camera: near and far from the depth terms, both conventions; the vertical FOV from the y scale
        const M4 rev = reversed_depth(p);
        double n = 0, f = 0, nr = 0, fr = 0;
        bool inf = true, infr = true;
        const bool plainOk = near_far(p[10], p[14], n, f, inf), revOk = near_far(rev[10], rev[14], nr, fr, infr);
        std::printf("     FSR camera: ordinary near %.4f far %.1f%s, reversed near %.4f far %.1f%s\n", n, f, inf ? " (infinite)" : "",
                    nr, fr, infr ? " (infinite)" : "");
        // LMU's as measured (run 3): reversed depth, m10 -3.7e-6, m14 0.075: near 0.075 m, far ~20 km.
        double ln = 0, lf = 0;
        bool linf = true;
        const bool lmuOk = near_far(-3.7e-6, 0.075, ln, lf, linf);
        double zn = 0, zf = 0;
        bool zinf = false;
        const bool zeroOk = near_far(0.0, 0.075, zn, zf, zinf);  // reversed with an infinite far plane
        check(plainOk && revOk && close_to(n, nr, 1e-9) && close_to(f, fr, 1e-6 * f) && !inf && !infr && n > 0 && f > n,
              "FSR's near and far are the same planes from either depth convention");
        check(lmuOk && close_to(ln, 0.075, 1e-6) && close_to(lf, 0.075 / 3.7e-6, 1) && !linf, "LMU's measured terms give 0.075 m and ~20 km");
        check(zeroOk && zinf && close_to(zn, 0.075, 1e-9) && zf == 1e6, "an infinite far plane is said so");
        check(close_to(vertical_fov(1.0), 3.14159265358979 / 2, 1e-9) && close_to(vertical_fov(1.0, 2.0), 2 * std::atan(0.5), 1e-12) &&
                  vertical_fov(0) == 0,
              "the vertical FOV from the y scale, a focus view's through its remap");
    }

    // The located FOV moved by the jitter: LMU's projection of it shows the image moved by exactly those pixels.
    const double sx = 0.3, sy = -0.2;
    double cx, cy;
    clip_shift_for(sx, sy, W, H, cx, cy);
    Tangents moved = fov;
    shift_tangents(moved, cx, cy);
    const M4 pj = projection_of(moved, 0.05, 20000);
    check(close_to(moved.right - moved.left, fov.right - fov.left, 1e-6) && close_to(moved.up - moved.down, fov.up - fov.down, 1e-6),
          "the FOV keeps its size");
    check(close_to(pj[8] - p[8], cx, 1e-12) && close_to(pj[9] - p[9], cy, 1e-12), "the projection's third row moves by the clip shift");
    const M4 view = view_of(120, 3, -45, 0.4);
    const Pixel plain = pixel_of(mul(view, p), W, H, 118, 2.5, -20), shifted = pixel_of(mul(view, pj), W, H, 118, 2.5, -20);
    check(close_to(shifted.x - plain.x, sx, 1e-6) && close_to(shifted.y - plain.y, sy, 1e-6),
          "the image moves by the pixels asked (x right, y down)");
    check(close_to(mul(mul(view, pj), clip_shift(-cx, -cy))[12], mul(view, p)[12], 1e-9), "the clip shift taken off gives the plain matrix");

    // A still world, the camera moving and turning, both frames jittered: the vector at the point's pixel leads to where
    // it was, both positions without jitter.
    {
        const M4 viewBefore = view_of(119.2, 3.02, -45.9, 0.38);
        double bx, by, cbx, cby;
        jitter_pixels(3, bx, by);
        clip_shift_for(bx, by, W, H, cbx, cby);
        const M4 renderedNow = mul(view, pj);                      // this frame, with its jitter (sx, sy)
        const M4 unjitteredBefore = mul(viewBefore, p);            // the frame before, its jitter taken off
        (void)cbx;
        (void)cby;
        M4 r;
        check(reprojection(renderedNow, unjitteredBefore, r), "the reprojection is made");
        bool all = true;
        const double points[][3] = {{118, 2.5, -20}, {125, 4, -10}, {110, 1, 30}, {121, 3, -44.2}};
        for (const auto& w : points) {
            const Pixel now = pixel_of(renderedNow, W, H, w[0], w[1], w[2]);
            const Pixel nowPlain = pixel_of(mul(view, p), W, H, w[0], w[1], w[2]);
            const Pixel before = pixel_of(unjitteredBefore, W, H, w[0], w[1], w[2]);
            double mx, my;
            all = all && motion_vector(r, cx, cy, W, H, now.x, now.y, now.depth, mx, my) &&
                  close_to(mx, before.x - nowPlain.x, 1e-5) && close_to(my, before.y - nowPlain.y, 1e-5);
        }
        check(all, "depth reprojection gives a still point's vector, jitter out of both ends");

        // Nothing moved: the vectors are zero whatever the jitter.
        M4 still;
        reprojection(renderedNow, mul(view, p), still);
        const Pixel now = pixel_of(renderedNow, W, H, 118, 2.5, -20);
        double mx, my;
        motion_vector(still, cx, cy, W, H, now.x, now.y, now.depth, mx, my);
        check(close_to(mx, 0, 1e-6) && close_to(my, 0, 1e-6), "a still camera gives zero vectors under jitter");
    }

    // LMU's scene depth is reversed: the same projection with 1 at the near plane and 0 far away. The image is the
    // same, and the reprojection works through it as through the ordinary one.
    {
        const M4 rev = reversed_depth(p);
        const M4 viewNow = view_of(120, 3, -45, 0.4), viewBefore = view_of(119.2, 3.02, -45.9, 0.38);
        const Pixel a = pixel_of(mul(viewNow, p), W, H, 118, 2.5, -20), b = pixel_of(mul(viewNow, rev), W, H, 118, 2.5, -20);
        check(close_to(a.x, b.x, 1e-9) && close_to(a.y, b.y, 1e-9) && close_to(a.depth + b.depth, 1, 1e-9),
              "reversed depth: the same pixel, the depth 1 minus the ordinary one");
        check(close_to(rev[10], 0.05 / (0.05 - 20000), 1e-12) && close_to(rev[14], 0.05 * 20000 / (20000 - 0.05), 1e-9),
              "reversed depth: the matrix a reversed projection has (n / (n - f), f n / (f - n))");
        M4 r;
        reprojection(mul(viewNow, rev), mul(viewBefore, rev), r);
        const Pixel before = pixel_of(mul(viewBefore, rev), W, H, 118, 2.5, -20);
        double mx, my;
        check(motion_vector(r, 0, 0, W, H, b.x, b.y, b.depth, mx, my) && close_to(mx, before.x - b.x, 1e-5) &&
                  close_to(my, before.y - b.y, 1e-5),
              "reversed depth: the reprojection's vector is right");
        // The mistake of run 3: reversed depth read through the ordinary projection moves a far point as a near one.
        M4 wrong;
        reprojection(mul(viewNow, p), mul(viewBefore, p), wrong);
        double wx, wy;
        const Pixel far = pixel_of(mul(viewNow, rev), W, H, 118, 40, 900);
        const Pixel farBefore = pixel_of(mul(viewBefore, rev), W, H, 118, 40, 900);
        const bool ok = motion_vector(wrong, 0, 0, W, H, far.x, far.y, far.depth, wx, wy);
        check(!ok || std::fabs(wx - (farBefore.x - far.x)) > 20 || std::fabs(wy - (farBefore.y - far.y)) > 20,
              "reversed depth read as ordinary gives a far point a wildly wrong vector (run 3)");
    }

    // The player's car: fixed in the tracking space, it moves on screen with the head alone. The eye's pose (OpenXR:
    // right-handed, -z forward) gives the view; a point straight ahead of an unturned eye lands in the image's middle
    // band, and two poses give its vector whatever the car did in the world.
    {
        const double q0[4] = {0, 0, 0, 1}, t0[3] = {0.1, 1.2, -0.3};
        const M4 h0 = head_view(q0, t0);
        check(rigid(h0), "the head's view matrix is rigid");
        const Pixel ahead = pixel_of(mul(h0, p), W, H, 0.1, 1.2, -0.3 - 0.8);  // 0.8 m in front of the eye (its -z)
        check(ahead.depth > 0 && ahead.depth < 1 && close_to(ahead.y, H / 2.0, 1e-6), "a point ahead of the eye is in front of it");
        const Pixel right = pixel_of(mul(h0, p), W, H, 0.1 + 0.2, 1.2, -0.3 - 0.8);
        const Pixel up = pixel_of(mul(h0, p), W, H, 0.1, 1.2 + 0.2, -0.3 - 0.8);
        check(right.x > ahead.x && up.y < ahead.y, "the tracking space's right and up are the image's right and up");
        // The head turns 3 degrees about the vertical and shifts 2 cm between the frames.
        const double a = 0.0524 / 2, q1[4] = {0, std::sin(a), 0, std::cos(a)}, t1[3] = {0.12, 1.2, -0.31};
        const M4 h1 = head_view(q1, t1), rev = reversed_depth(p);
        M4 r;
        reprojection(mul(h1, rev), mul(h0, rev), r);
        const double dash[3] = {0.25, 1.0, -1.0};  // a point on the dashboard, in the tracking space
        const Pixel now = pixel_of(mul(h1, rev), W, H, dash[0], dash[1], dash[2]);
        const Pixel before = pixel_of(mul(h0, rev), W, H, dash[0], dash[1], dash[2]);
        double mx, my;
        check(motion_vector(r, 0, 0, W, H, now.x, now.y, now.depth, mx, my) && close_to(mx, before.x - now.x, 1e-5) &&
                  close_to(my, before.y - now.y, 1e-5) && std::fabs(mx) > 5,
              "the car's vector is the head's motion alone");
    }

    // The car's box: a pixel's place in the tracking space, from its depth through the head's view, against a box
    // around the head. The dashboard and the nose are the car; the road ahead of the nose and the road beside the car
    // (within 2.5 m of the eye, which a distance threshold took for the car) are the world.
    {
        const double q[4] = {0, std::sin(0.1), 0, std::cos(0.1)}, head[3] = {0.35, 1.1, 0.2};  // the head turned a little
        const M4 rendered = mul(head_view(q, head), reversed_depth(p));
        M4 clipToTracking;
        check(invert(rendered, clipToTracking), "the head's view x projection inverts");
        const CarBox box;
        const auto in_box = [&](double x, double y, double z) {
            const Pixel px = pixel_of(rendered, W, H, x, y, z);
            return in_car_box(clipToTracking, px.x / W * 2 - 1, 1 - px.y / H * 2, px.depth, head, box);
        };
        check(in_box(0.35 + 0.2, 1.1 - 0.4, 0.2 - 0.7), "the dashboard is in the car's box");
        check(in_box(0.35, 1.1 - 0.6, 0.2 - 2.4), "the nose, 2.4 m ahead, is in the car's box");
        check(!in_box(0.35, 1.1 - 1.2, 0.2 - 6.0), "the road 6 m ahead is the world");
        check(!in_box(0.35 - 1.9, 1.1 - 1.2, 0.2 - 1.2), "the road beside the car, 2.3 m from the eye, is the world");
        check(!in_box(0.35 - 30, 1.1 + 5, 0.2 - 400), "the far scenery is the world");
    }

    // The focus view: the eye's clip through a remap that carries the focus view's own jitter; its box moves between
    // the frames (the gaze).
    {
        const unsigned FW = 1280, FH = 1300;
        const double a = 4, b = -0.3, c = 1.6, dd = -0.08;         // this frame's remap from the jittered eye
        const double ab = 4, bb = -0.25, cb = 1.6, db = -0.1;      // the frame before's (the box elsewhere)
        double fx, fy;
        clip_shift_for(-0.4, 0.25, FW, FH, fx, fy);
        const M4 eyeNow = mul(view, pj), eyeBefore = mul(view_of(119.2, 3.02, -45.9, 0.38), p);
        const M4 renderedNow = mul(eyeNow, clip_remap_matrix(a, b + fx, c, dd + fy));
        const M4 plainNow = mul(eyeNow, clip_remap_matrix(a, b, c, dd));
        const M4 unjitteredBefore = mul(eyeBefore, clip_remap_matrix(ab, bb, cb, db));
        M4 r;
        reprojection(renderedNow, unjitteredBefore, r);
        const Pixel now = pixel_of(renderedNow, FW, FH, 121, 3, -30), nowPlain = pixel_of(plainNow, FW, FH, 121, 3, -30);
        const Pixel before = pixel_of(unjitteredBefore, FW, FH, 121, 3, -30);
        double mx, my;
        check(close_to(now.x - nowPlain.x, -0.4, 1e-6) && close_to(now.y - nowPlain.y, 0.25, 1e-6),
              "the remap's shift moves the focus view by its own jitter");
        check(motion_vector(r, fx, fy, FW, FH, now.x, now.y, now.depth, mx, my) && close_to(mx, before.x - nowPlain.x, 1e-5) &&
                  close_to(my, before.y - nowPlain.y, 1e-5),
              "the focus view's vectors follow the camera and its moving box");
    }

    // The focus box measured on the eye's jittered projection, moved back by the clip shift: as measured on the plain
    // one (DLAA's output has no jitter, and the layer composes the periphery with these eye tangents). The focus view's
    // own tangents and projection don't move (the box is the gaze's).
    {
        float pf[16], pjf[16], focusPlain[16], focusJittered[16];
        for (int i = 0; i < 16; ++i) {
            pf[i] = static_cast<float>(p[i]);
            pjf[i] = static_cast<float>(pj[i]);
        }
        simqvfr::FocusBox plainBox, box;
        simqvfr::focus_projection(pf, 0.3, 0.3, 0.1, -0.05, plainBox, focusPlain);
        simqvfr::focus_projection(pjf, 0.3, 0.3, 0.1, -0.05, box, focusJittered);
        check(!close_to(box.eyeTan[0], plainBox.eyeTan[0], 1e-5) && !close_to(box.rect[0], plainBox.rect[0], 1e-6),
              "the jitter moves the box's eye tangents and its place in the eye's image");
        unshift_box(box, cx, cy);
        bool same = true;
        for (int i = 0; i < 4; ++i)
            same = same && close_to(box.eyeTan[i], plainBox.eyeTan[i], 1e-5) && close_to(box.focusTan[i], plainBox.focusTan[i], 1e-6) &&
                   close_to(box.rect[i], plainBox.rect[i], 1e-5);
        check(same, "moved back by the clip shift, the box is the plain projection's");
        check(close_to(focusPlain[0], focusJittered[0], 1e-6) && close_to(focusPlain[8], focusJittered[8], 1e-6) &&
                  close_to(focusPlain[5], focusJittered[5], 1e-6) && close_to(focusPlain[9], focusJittered[9], 1e-6),
              "the focus view's projection is the same either way");
    }

    // The gate's verdicts (values from lmu_dlss_check's moving scene and its control).
    check(!std::strcmp(gate_verdict(0.084, 0.026, 0.045), ": fit"), "colour: well below standing is a fit");
    check(!std::strcmp(gate_verdict(0.03, 0.029, 0.05), ": fit to the pixel"),
          "colour: little motion but well below a pixel off is a fit to the pixel");
    check(!std::strcmp(gate_verdict(0.0505, 0.0516, 0.0526), ": no better than none"),
          "colour: detail finer than a pixel reads no better than none");
    check(!std::strcmp(gate_verdict(0.05, 0.07, 0.07), ": WORSE than none"), "colour: above standing is worse");
    check(!std::strcmp(gate_depth_verdict(0.44, 0.93), ": fit") && !std::strcmp(gate_depth_verdict(1, 1), ": fit (little motion)"),
          "depth: 85% or more agreeing is a fit, with standing too a fit with little motion");
    check(!std::strcmp(gate_depth_verdict(0.70, 0.62), ": WORSE than none") && !std::strcmp(gate_depth_verdict(0.5, 0.6), ": partly"),
          "depth: fewer than standing is worse, else below 85% partly");

    // Any game build (view_pair.h): the pass's camera from a draw's viewMatrix and viewProjMatrix, as LMU uploads them
    // (floats, reversed depth, far from the world's origin), and the eye's own told from a mirror's.
    {
        const M4 camView = view_of(1834.25, 31.5, -2207.75, 0.7);
        const M4 eyeP = projection_of(fov, 0.075, 1e7);
        const M4 vp = mul(camView, reversed_depth(eyeP));  // what the GPU applies: depth 1 near, 0 far
        float v[16], vpf[16], eyeF[16];
        for (int i = 0; i < 16; ++i) {
            v[i] = static_cast<float>(camView[i]);
            vpf[i] = static_cast<float>(vp[i]);
            eyeF[i] = static_cast<float>(eyeP[i]);
        }
        float got[16];
        check(lmu::projection_of_pair(v, vpf, got) && projection(from_floats(got)),
              "view pair: inverse(view) x viewProj is a projection of the slots' shape");
        check(close_to(got[0], eyeP[0], 1e-5 * eyeP[0]) && close_to(got[5], eyeP[5], 1e-5 * eyeP[5]) &&
                  close_to(got[8], eyeP[8], 1e-4) && close_to(got[9], eyeP[9], 1e-4),
              "view pair: its x and y terms are the eye's");
        check(close_to(got[10], eyeP[10], 1e-4) && close_to(got[14], eyeP[14], 2e-4 * std::fabs(eyeP[14]) + 1e-5),
              "view pair: its depth terms are the ordinary convention's (the module reverses them again)");
        check(lmu::same_eye(got, eyeF), "view pair: the eye's own camera is the eye's");
        {  // DLSS's jitter a frame apart: up to a pixel each way at a 1199-wide eye (2 / 1199 in NDC)
            float jittered[16];
            std::memcpy(jittered, got, sizeof(jittered));
            jittered[8] += 2.0f / 1199;
            jittered[9] -= 2.0f / 963;
            check(lmu::same_eye(jittered, eyeF), "view pair: the eye's camera a jitter phase on is still the eye's");
        }
        const Tangents narrow{-0.3, 0.3, -0.2, 0.2};  // a mirror's camera, drawn in the same pass
        const M4 mirror = mul(camView, reversed_depth(projection_of(narrow, 0.075, 1e7)));
        float mf[16], mirrorP[16];
        for (int i = 0; i < 16; ++i)
            mf[i] = static_cast<float>(mirror[i]);
        check(lmu::projection_of_pair(v, mf, mirrorP) && !lmu::same_eye(mirrorP, eyeF), "view pair: a mirror's isn't the eye's");
        float bent[16];
        std::memcpy(bent, v, sizeof(bent));
        bent[0] *= 1.1f;  // not rigid
        check(!lmu::projection_of_pair(bent, vpf, mirrorP), "view pair: a view that isn't rigid refused");
        float skew[16];
        std::memcpy(skew, vpf, sizeof(skew));
        const M4 sheared = mul(camView, mul(M4{1, 0.2, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, reversed_depth(eyeP)));
        for (int i = 0; i < 16; ++i)
            skew[i] = static_cast<float>(sheared[i]);
        check(!lmu::projection_of_pair(v, skew, mirrorP), "view pair: a product not of the shape refused");
    }

    {  // The camera ring when full (view_pair.h pair_to_replace): the world's camera stays, the rest go in turn.
        std::uint32_t world[16] = {};
        world[5] = 930;  // the world's camera
        int next = 0;
        bool kept = true, turned = true;
        int last = -1;
        for (int i = 0; i < 600; ++i) {  // a grid's worth of the cars' own cameras, none with static-world draws
            const int at = lmu::pair_to_replace(world, 16, next);
            kept = kept && at != 5;
            turned = turned && at != last;
            last = at;
            world[at] = 0;
            next = (at + 1) % 16;
        }
        check(kept, "view pair: a full ring never gives up the pair with the most static-world draws");
        check(turned, "view pair: a full ring replaces its other pairs in turn");
        std::uint32_t ones[16];
        for (auto& w : ones)
            w = 1;
        ones[3] = 0;
        check(lmu::pair_to_replace(ones, 16, 7) == 3, "view pair: the pair with the fewest static-world draws goes");
        const M4 camView = view_of(459.8, 21.0, -373.4, 0.7);
        float vf[16];
        for (int i = 0; i < 16; ++i)
            vf[i] = static_cast<float>(camView[i]);
        double at[3];
        lmu::camera_position(vf, at);
        check(std::fabs(at[0] - 459.8) < 0.01 && std::fabs(at[1] - 21.0) < 0.01 && std::fabs(at[2] + 373.4) < 0.01,
              "view pair: the camera's place from its view matrix");
    }

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
