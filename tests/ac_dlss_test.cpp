// Assetto Corsa's mod 0.9.11, the upscaler's pure parts (src/games/ac/mod_upscale_logic.h), the UI mask's HUD shaders
// (mod_fgen_logic.h FgenUiShaders) and the cars census (mod_cars_logic.h), each check with a control that must fail:
//  - the focus view's jitter: a known jitter sequence (Halton, eight phases) through each eye's projection and the twins'
//    remap shifted by up_focus_remap: every view's drawn offset (simulated through the clip maths, both eyes with their
//    own remaps, both focus views) equals the jitter handed to the service, in sign and size; the unshifted remap
//    (control) gives the eye's jitter times the focus density instead;
//  - the vectors' postProjection: the eye's jitter taken out of a jittered projection, and a focus view's remap after
//    it plus the service's own clip shift, reproduce the clip as drawn;
//  - 0.9.20, the focus views' motion: the box moved 3.5 focus pixels gives the helper's vector +3.5 (the frame before's
//    box handed as postProjectionBefore; the current box for both, the control, gives 0), the measure's sample and its
//    gate with the control;
//  - render sizes (even, at most the output, scale 1 the output), the reset rule, the switch rule;
//  - the gates' logic with their controls (dlss-inputs and its flipped sign, dlss-steady and its negated jitter);
//  - two HUD shaders alternating: both found every frame;
//  - the cars census: two cars of one model sharing vertex buffers (ambiguous), parts drawn in another order the next
//    frame (the mesh follows them, the order doesn't), the player's car told from another by distance and speed;
//  - 0.9.15, the flicker's keys: their defaults (as before, but the focus mask's hole repaired), the cycle's order,
//    lengths and resets, each phase's variant; the rectangles handed for a focus view at scale 1 and 0.5 (and a
//    viewport off the pixel grid, the control); the foreign-pixel measure's reference: a clean frame counts nothing, a
//    1-pixel beige line the input doesn't have counts as foreign_chroma and as a line (not as luma, not as overshoot),
//    a flash counts, a bright thing in both doesn't.
#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <string>
#include <vector>

#include "games/ac/mod_cars_logic.h"
#include "games/ac/mod_fgen_logic.h"
#include "games/ac/mod_jitter_logic.h"
#include "games/ac/mod_upscale_logic.h"
#include "games/ac/mod_upscale_measure.h"
#include "games/ac/mod_w2_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

// The owner's sizes (session-20261216): the eye 2595x2084, the focus view 1298x1042 over a box of a quarter of each axis.
constexpr uint32_t W = 2595, H = 2084, FW = 1298, FH = 1042;
const float kEyeTan[2][4] = {{-1.30f, 0.98f, 1.10f, -1.22f}, {-0.98f, 1.30f, 1.10f, -1.22f}};

// A clip point (x, y, w) of the eye's unjittered projection; the jittered one adds (cx w, cy w).
struct Clip {
    double x, y, w;
};

// The focus view's pixel position of a clip point through remap abcd (x' = a x + b w, y' = c y + d w) over rw x rh.
void focus_px(const float (&r)[4], const Clip& c, uint32_t rw, uint32_t rh, double& px, double& py) {
    const double x = r[0] * c.x + r[1] * c.w, y = r[2] * c.y + r[3] * c.w;
    px = (x / c.w + 1) * rw / 2;
    py = (1 - y / c.w) * rh / 2;
}

void focus_jitter() {
    double worst = 0, worstControl = 1e9, ratio = 0;
    int judged = 0;
    for (int eye = 0; eye < 2; ++eye) {
        // The box a quarter of the eye's tangents, off-centre for eye 1 (the gaze), as W2 makes it.
        float focus[4];
        w2_focus_tan(kEyeTan[eye], eye ? 0.12f : -0.05f, eye ? -0.08f : 0.02f, 0.25, 0.25, focus);
        const W2Rect f = w2_on_eye(kEyeTan[eye], focus, static_cast<float>(W), static_cast<float>(H));
        float remap0[4];
        w2_remap({0, 0, static_cast<float>(W), static_cast<float>(H)}, f, remap0);
        ratio = FW / f.w;
        for (int scaleStep = 0; scaleStep < 2; ++scaleStep) {
            // DLAA (the focus view's size) and Performance (half: drawn smaller, even).
            const uint32_t rw = scaleStep ? up_render_size(FW, 0.5) : FW, rh = scaleStep ? up_render_size(FH, 0.5) : FH;
            for (int p = 0; p < kJitterPhases; ++p) {
                double jx, jy, fx, fy;
                jitter_phase(p, jx, jy);
                jitter_phase(p + 3, fx, fy);  // (the focus view's own phase: another point of the sequence)
                double cx, cy;
                up_clip_shift(static_cast<float>(jx), static_cast<float>(jy), W, H, cx, cy);
                float remap[4];
                up_focus_remap(remap0, cx, cy, static_cast<float>(fx), static_cast<float>(fy), rw, rh, remap);
                for (const Clip c : {Clip{0.3, -0.2, 1.4}, Clip{-0.7, 0.5, 0.6}, Clip{0.05, 0.9, 12.0}}) {
                    const Clip drawn = {c.x + cx * c.w, c.y + cy * c.w, c.w};
                    double ux, uy, dx, dy, kx, ky;
                    focus_px(remap0, c, rw, rh, ux, uy);      // unjittered
                    focus_px(remap, drawn, rw, rh, dx, dy);   // as drawn
                    focus_px(remap0, drawn, rw, rh, kx, ky);  // the control: the remap not shifted
                    worst = std::fmax(worst, std::fmax(std::fabs(dx - ux - fx), std::fabs(dy - uy - fy)));
                    if (std::fabs(fx - jx * rw / f.w) > 0.05 || std::fabs(fy - jy * rh / f.h) > 0.05)
                        worstControl =
                            std::fmin(worstControl, std::fmax(std::fabs(kx - ux - fx), std::fabs(ky - uy - fy)));
                    ++judged;
                }
                // up_focus_drawn (the gate's) says the same from the remaps alone.
                double gx, gy;
                up_focus_drawn(remap, remap0, cx, cy, rw, rh, gx, gy);
                worst = std::fmax(worst, std::fmax(std::fabs(gx - fx), std::fabs(gy - fy)));
                // The eye's own drawn offset through the jittered FOV (jitter_tangents moves the picture by jx, jy).
                double t[4], ox0, oy0, ox1, oy1;
                const double et[4] = {kEyeTan[eye][0], kEyeTan[eye][1], kEyeTan[eye][2], kEyeTan[eye][3]};
                up_tangents(kEyeTan[eye], jx, jy, W, H, t);
                up_off_axis(et, ox0, oy0);
                up_off_axis(t, ox1, oy1);
                worst = std::fmax(worst,
                                  std::fmax(std::fabs(-(ox1 - ox0) * W / 2 - jx), std::fabs((oy1 - oy0) * H / 2 - jy)));
            }
        }
    }
    char what[400];
    std::snprintf(
        what, sizeof(what),
        "ac_dlss gate focus-jitter: views=4 phases=%d points=%d worst_px=%.2e (each view's drawn offset against "
        "the jitter handed to the service; the eye's shift reaches the focus view %.4fx, the remap's offsets "
        "take the difference) -> %s",
        kJitterPhases, judged, worst, ratio, worst < 1e-3 ? "PASS" : "CHECK");
    check(worst < 1e-3, what);
    std::snprintf(what, sizeof(what),
                  "ac_dlss gate focus-jitter control: the remap not shifted: closest miss %.3f px -> %s", worstControl,
                  worstControl > 0.05 ? "FAIL as it must" : "CHECK");
    check(worstControl > 0.05, what);
}

// clip' = clip x M (row vector [x y z w]).
void apply(const double (&m)[16], const double (&c)[4], double (&out)[4]) {
    for (int j = 0; j < 4; ++j) out[j] = c[0] * m[j] + c[1] * m[4 + j] + c[2] * m[8 + j] + c[3] * m[12 + j];
}

void post_projection() {
    const float remap0[4] = {3.99f, -0.42f, 4.0f, 0.37f};
    const double cx = 2 * 0.31 / W, cy = -2 * -0.27 / H;
    const float jfx = -0.21f, jfy = 0.44f;
    float remap[4];
    up_focus_remap(remap0, cx, cy, jfx, jfy, FW, FH, remap);
    double worst = 0, control = 0;
    for (const double z : {-0.7, -3.0, -40.0}) {
        // The game's clip as drawn (its projection jittered: x += cx w, y += cy w).
        const double w = -z, c0[4] = {0.2 * w, -0.4 * w, 0.9 * w, w};
        const double drawn[4] = {c0[0] + cx * w, c0[1] + cy * w, c0[2], w};
        // The eye: the helper's P x post (the jitter taken out) x its own shift S equals the drawn clip.
        double post[16], un[4];
        up_post_projection(cx, cy, nullptr, post);
        apply(post, drawn, un);
        worst = std::fmax(worst, std::fmax(std::fabs(un[0] - c0[0]), std::fabs(un[1] - c0[1])));
        // The focus view: P x post (jitter out, the unshifted remap) then the service's shift of jf equals the shifted
        // remap of the drawn clip.
        double fpost[16], f[4];
        up_post_projection(cx, cy, remap0, fpost);
        apply(fpost, drawn, f);
        double fcx, fcy;
        up_clip_shift(jfx, jfy, FW, FH, fcx, fcy);
        const double helper[2] = {f[0] + fcx * f[3], f[1] + fcy * f[3]};
        const double shader[2] = {remap[0] * drawn[0] + remap[1] * drawn[3], remap[2] * drawn[1] + remap[3] * drawn[3]};
        worst = std::fmax(worst, std::fmax(std::fabs(helper[0] - shader[0]), std::fabs(helper[1] - shader[1])));
        // The control: the jittered projection handed as it is (no postProjection) is off by the eye's shift.
        double rm[16], g[4];
        up_remap_matrix(remap0, rm);
        apply(rm, drawn, g);
        control = std::fmax(control, std::fabs(g[0] + fcx * g[3] - shader[0]));
    }
    char what[300];
    std::snprintf(
        what, sizeof(what),
        "postProjection: the eye's jitter taken out of cbCamera's jittered projection, the focus view's remap "
        "after it and the service's shift reproduce the clip as drawn (worst %.2e); control (no un-jitter): off "
        "by %.2e",
        worst, control);
    check(worst < 1e-5 && control > 1e-3, what);  // (the remap is floats: 1e-5 clip is 0.007 focus px)
    double zero[16];
    up_post_projection(0, 0, nullptr, zero);
    bool allZero = true;
    for (double x : zero) allZero = allZero && x == 0;
    double plain[16], old[16];
    up_post_projection(0, 0, remap0, plain);
    fgen_post_projection(remap0, old);
    bool same = true;
    for (int i = 0; i < 16; ++i) same = same && plain[i] == old[i];
    check(allZero && same,
          "without jitter the postProjection is today's: all zero for an eye, the remap for a focus view");
}

// 0.9.20: the focus views' motion. The box moved right by 3.5 focus pixels between two frames, the head and the world
// still, the eye jittered differently in each: the vector the helper makes (its convention: the frame before's clip
// through postProjectionBefore, less this frame's through postProjection, in focus pixels) is +3.5, 0; the current box
// for both (the control) gives 0. Then the measure's sample, a moving point, the gate and its control, the half decode.
void focus_vector(const float (&remapNow)[4], const float (&remapBefore)[4], double cxNow, double cxBefore,
                  const double (&c0)[4], const double (&c0Before)[4], bool sameBox, double (&vFocus)[2],
                  double (&vEye)[2]) {
    const double cy = -2 * 0.13 / H;
    const double drawnNow[4] = {c0[0] + cxNow * c0[3], c0[1] + cy * c0[3], c0[2], c0[3]};
    const double drawnBefore[4] = {c0Before[0] + cxBefore * c0Before[3], c0Before[1] + cy * c0Before[3], c0Before[2],
                                   c0Before[3]};
    double post[16], postBefore[16], n[4], b[4];
    up_post_projection(cxNow, cy, remapNow, post);
    up_post_projection(cxBefore, cy, sameBox ? remapNow : remapBefore, postBefore);
    apply(post, drawnNow, n);
    apply(postBefore, drawnBefore, b);
    vFocus[0] = (b[0] / b[3] - n[0] / n[3]) * FW / 2;
    vFocus[1] = -(b[1] / b[3] - n[1] / n[3]) * FH / 2;
    up_post_projection(cxNow, cy, nullptr, post);
    up_post_projection(cxBefore, cy, nullptr, postBefore);
    apply(post, drawnNow, n);
    apply(postBefore, drawnBefore, b);
    vEye[0] = (b[0] / b[3] - n[0] / n[3]) * W / 2;
    vEye[1] = -(b[1] / b[3] - n[1] / n[3]) * H / 2;
}

void focus_motion() {
    float focus[4];
    w2_focus_tan(kEyeTan[0], -0.05f, 0.02f, 0.25, 0.25, focus);
    const W2Rect fNow = w2_on_eye(kEyeTan[0], focus, static_cast<float>(W), static_cast<float>(H));
    W2Rect fBefore = fNow;
    fBefore.x -= 3.5f * fNow.w / FW;  // the box 3.5 focus pixels to the left the frame before
    const W2Rect full = {0, 0, static_cast<float>(W), static_cast<float>(H)};
    float rNow[4], rBefore[4];
    w2_remap(full, fNow, rNow);
    w2_remap(full, fBefore, rBefore);
    const double w = 12.0, c0[4] = {-0.11 * w, 0.05 * w, 0.99 * w, w};  // a road point 12 m out, in the box
    const double cxNow = 2 * 0.31 / W, cxBefore = 2 * -0.44 / W;
    double v[2], ve[2], vc[2], vce[2];
    focus_vector(rNow, rBefore, cxNow, cxBefore, c0, c0, false, v, ve);
    focus_vector(rNow, rBefore, cxNow, cxBefore, c0, c0, true, vc, vce);
    char what[400];
    std::snprintf(what, sizeof(what),
                  "focus motion: box at %.3f -> %.3f eye px (a %.5f, b %.6f -> %.6f): the helper's vector %.4f, %.4f "
                  "focus px (expected +3.5, 0), the eye's %.4f, %.4f; control (the current box for both): %.4f, %.4f",
                  fBefore.x, fNow.x, rNow[0], rBefore[1], rNow[1], v[0], v[1], ve[0], ve[1], vc[0], vc[1]);
    check(std::fabs(v[0] - 3.5) < 2e-3 && std::fabs(v[1]) < 2e-3 && std::fabs(ve[0]) < 1e-6 &&
              std::fabs(ve[1]) < 1e-6 && std::fabs(vc[0]) < 1e-3,
          what);
    // The measure's sample on it, and on a point that moved in the world (the eye's vector not zero).
    const float now[4] = {fNow.x, fNow.y, fNow.w, fNow.h}, before[4] = {fBefore.x, fBefore.y, fBefore.w, fBefore.h};
    UpMotionSample s, sm, sc;
    const float vE[2] = {static_cast<float>(ve[0]), static_cast<float>(ve[1])},
                vF[2] = {static_cast<float>(v[0]), static_cast<float>(v[1])},
                vC[2] = {static_cast<float>(vc[0]), static_cast<float>(vc[1])};
    const bool ok = up_motion_sample(now, before, FW, FH, vE, vF, s);
    const double moved[4] = {c0[0] + 0.004 * w, c0[1] - 0.003 * w, c0[2], w};
    focus_vector(rNow, rBefore, cxNow, cxBefore, c0, moved, false, v, ve);
    const float vE2[2] = {static_cast<float>(ve[0]), static_cast<float>(ve[1])},
                vF2[2] = {static_cast<float>(v[0]), static_cast<float>(v[1])};
    const bool okm = up_motion_sample(now, before, FW, FH, vE2, vF2, sm);
    const bool okc = up_motion_sample(now, before, FW, FH, vE, vC, sc);
    std::snprintf(what, sizeof(what),
                  "the measure's sample: move %.4f residual %.5f control %.4f; a moving point (eye %.3f,%.3f px) "
                  "residual %.5f; the control's vectors residual %.4f",
                  s.move, s.residual, s.control, ve[0], ve[1], sm.residual, sc.residual);
    check(ok && okm && okc && std::fabs(s.move - 3.5) < 1e-3 && s.residual < 5e-3 &&
              std::fabs(s.control - 3.5) < 5e-3 && sm.residual < 5e-3 && std::fabs(sc.residual - 3.5) < 5e-3,
          what);
    float bigger[4] = {before[0], before[1], before[2] * 1.01f, before[3]};
    check(!up_motion_sample(now, bigger, FW, FH, vE, vF, s), "the measure's sample: a box of another size is skipped");
    // The gate: 200 frames of a wandering box (0.2 to 4 px) with vectors carrying it, and without it (the control).
    UpMotionWindow right, wrong, still;
    for (int i = 0; i < 200; ++i) {
        const double d = 0.2 + 3.8 * ((i * 37) % 100) / 100.0;
        const float b2[4] = {now[0] - static_cast<float>(d * now[2] / FW), now[1], now[2], now[3]};
        const float zero[2] = {0, 0}, carry[2] = {static_cast<float>(d), 0};
        UpMotionSample a, c;
        up_motion_sample(now, b2, FW, FH, zero, carry, a);
        up_motion_sample(now, b2, FW, FH, zero, zero, c);
        right.add(a);
        wrong.add(c);
        up_motion_sample(now, now, FW, FH, zero, zero, a);
        still.add(a);
    }
    right.resets = 1;
    bool pass = false, failed = false, wrongPass = true, stillFailed = true;
    const std::string g = up_gate_focus_motion(right, true, pass),
                      gc = up_gate_focus_motion_control(right, true, failed);
    const std::string gw = up_gate_focus_motion(wrong, true, wrongPass),
                      gs = up_gate_focus_motion_control(still, true, stillFailed);
    std::printf("    %s\n    %s\n    %s\n    %s\n    %s\n", g.c_str(), gc.c_str(), gw.c_str(), gs.c_str(),
                up_motion_line(3, 2, right).c_str());
    check(pass && g.find("-> PASS") != std::string::npos, "dlss-focus-motion PASS: vectors that carry the box's move");
    check(failed && gc.find("FAIL as it must") != std::string::npos,
          "dlss-focus-motion control FAIL as it must: the same samples without the box's move miss");
    check(!wrongPass, "dlss-focus-motion: vectors that don't carry the box's move are a CHECK");
    check(!stillFailed && gs.find("too still to tell") != std::string::npos,
          "dlss-focus-motion control: a still box can't tell (CHECK)");
    check(up_half(0x3C00) == 1.0f && up_half(0xC100) == -2.5f && up_half(0x4300) == 3.5f && up_half(0) == 0.0f,
          "the vectors' half floats decoded");
}

void sizes_and_rules() {
    bool even = true, within = true;
    for (uint32_t out = 2; out < 3000; out += 7)
        for (const double s : {0.5, 0.58, 0.667, 0.77, 0.999}) {
            const uint32_t r = up_render_size(out, s);
            even = even && (r % 2 == 0 || r <= 2);
            within = within && r <= out && r >= 1;
        }
    check(even && within && up_render_size(1298, 1.0) == 1298 && up_render_size(1299, 1.0) == 1299 &&
              up_render_size(1298, 0.5) == 650 && up_render_size(1042, 0.5) == 522,
          "render sizes: even, at most the output; scale 1 the output itself (DLAA); 1298x1042 at 0.5 -> 650x522");
    check(up_reset(UINT64_MAX, 5) && !up_reset(4, 5) && up_reset(3, 5), "reset: first, after a gap; not consecutive");
    check(!up_reset(4, 5) == true && up_reset(4, 6), "reset control: a gap of one frame resets");
    UpSwitch s;
    UpSwitchTally t;
    up_switch_step(s, t, 1, 1, 1.0, 10);
    up_switch_step(s, t, 1, 2, 1.0, 20);  // DLSS -> FSR
    up_switch_evaluated(s);
    up_switch_step(s, t, 0, 0, 1.0, 30);  // off: nothing to wait for
    up_switch_step(s, t, 1, 1, 0.5, 40);  // on again, never evaluated
    up_switch_step(s, t, 1, 1, 0.5, 40 + kUpSwitchFrames + 1);
    bool pass = false;
    const std::string line = up_gate_switch(t, true, pass);
    check(t.switches == 3 && t.failed == 1 && !pass, ("switches: counted, one never evaluated fails: " + line).c_str());
}

void gates() {
    // dlss-inputs: samples measured where the jittered FOV puts them pass; the control (sign flipped) fails.
    UpInputsGate g;
    g.live = true;
    g.fit = "world 90.0/500 cockpit 85.0/120";
    g.fitPass = true;
    g.frames = g.colourOk = g.depthOk = 100;
    for (int p = 0; p < 16; ++p) {
        double jx, jy;
        jitter_phase(p, jx, jy);
        UpFollowSample s;
        std::copy(kEyeTan[p & 1], kEyeTan[p & 1] + 4, s.eyeTan);
        s.jitter[0] = static_cast<float>(jx);
        s.jitter[1] = static_cast<float>(jy);
        s.w = W;
        s.h = H;
        double t[4];
        up_tangents(s.eyeTan, jx, jy, W, H, t);
        up_off_axis(t, s.measured[0], s.measured[1]);
        // the focus view drawn through the shifted remap
        float focus[4];
        w2_focus_tan(s.eyeTan, 0, 0, 0.25, 0.25, focus);
        const W2Rect f = w2_on_eye(s.eyeTan, focus, static_cast<float>(W), static_cast<float>(H));
        w2_remap({0, 0, static_cast<float>(W), static_cast<float>(H)}, f, s.remap0);
        double fx, fy, cx, cy;
        jitter_phase(p + 5, fx, fy);
        up_clip_shift(s.jitter[0], s.jitter[1], W, H, cx, cy);
        up_focus_remap(s.remap0, cx, cy, static_cast<float>(fx), static_cast<float>(fy), FW, FH, s.remapDrawn);
        s.focus = true;
        s.focusJitter[0] = static_cast<float>(fx);
        s.focusJitter[1] = static_cast<float>(fy);
        s.rw = FW;
        s.rh = FH;
        up_follow_add(g.follow, s);
    }
    bool pass = false, ctl = false;
    const std::string line = up_gate_inputs(g, pass), control = up_gate_inputs_control(g, ctl);
    std::printf("    %s\n    %s\n", line.c_str(), control.c_str());
    check(pass && g.follow.focusFollowed == g.follow.focusJudged, ("dlss-inputs PASS: " + line).c_str());
    check(ctl, ("dlss-inputs control FAIL as it must: " + control).c_str());
    // A game that drew the jitter flipped: CHECK.
    UpInputsGate bad = g;
    bad.follow = UpFollowTally();
    for (int p = 0; p < 16; ++p) {
        double jx, jy;
        jitter_phase(p, jx, jy);
        UpFollowSample s;
        std::copy(kEyeTan[0], kEyeTan[0] + 4, s.eyeTan);
        s.jitter[0] = static_cast<float>(jx);
        s.jitter[1] = static_cast<float>(jy);
        s.w = W;
        s.h = H;
        double t[4];
        up_tangents(s.eyeTan, -jx, -jy, W, H, t);
        up_off_axis(t, s.measured[0], s.measured[1]);
        up_follow_add(bad.follow, s);
    }
    up_gate_inputs(bad, pass);
    check(!pass, "dlss-inputs: a jitter drawn with the wrong sign is a CHECK");
    // dlss-steady: the output steadier than the input passes; its control (negated jitter) as wobbly fails.
    UpSteadyTally st, neg;
    for (int i = 0; i < 400; ++i) {
        const float shake = 0.02f * ((i % 7) - 3);
        up_steady_add(st, {0.5f, 0.5f, 0.02f, 0.5f + shake, 0.5f + shake * 0.1f, 0.03f});
        up_steady_add(neg, {0.5f, 0.5f, 0.02f, 0.5f + shake, 0.5f + shake * 1.5f, 0.03f});
        up_steady_add(st, {0.5f, 0.5f, 0.5f, 0.9f, 0.1f, 0.5f});  // moving texels: not judged
    }
    up_gate_steady(st, true, pass);
    bool failed = false;
    UpSelftestWindow ran;
    ran.from = 1234;
    const std::string sc = up_gate_steady_control(neg, true, ran, failed);
    check(pass && st.texels == 400, "dlss-steady PASS where the output is steadier; moving texels left out");
    check(failed && sc.find("window from session frame 1234") != std::string::npos,
          ("dlss-steady control FAIL as it must: " + sc).c_str());
    // 0.9.12, the control's window: started by the first still pair after session frame 300, once.
    {
        UpSelftestWindow w;
        bool armed = up_selftest_arm(w, true, 120, 700, 122);     // still, but before frame 300 (the car on the grid?)
        armed = armed || up_selftest_arm(w, true, 360, 40, 362);  // after 300, moving
        const bool firstStill = up_selftest_arm(w, true, 396, 520, 399);
        const bool again = up_selftest_arm(w, true, 432, 700, 435);
        UpSelftestWindow off;
        const bool offArmed = up_selftest_arm(off, false, 400, 700, 402);
        check(!armed && firstStill && !again && !offArmed && w.from == 400 && w.triggerPair == 396 &&
                  w.triggerStill == 520 && up_selftest_frame(w, true, 400) && up_selftest_frame(w, true, 459) &&
                  !up_selftest_frame(w, true, 460) && !up_selftest_frame(w, true, 399) &&
                  !up_selftest_frame(w, false, 420),
              "the steady control's window: not before session frame 300, not on a moving pair, from the frame after "
              "the first still pair for 60 frames, once; not without ac_upscale_selftest");
        // A session that never offered a still moment: the control's line says so (and the stillest pair).
        UpSelftestWindow never;
        up_selftest_arm(never, true, 500, 150, 502);
        up_selftest_arm(never, true, 900, 90, 902);
        UpSteadyTally none;
        bool f2 = true;
        const std::string nl = up_gate_steady_control(none, true, never, f2);
        check(!f2 && nl.find("offered no still moment after session frame 300: the stillest pair had 150 still "
                             "texels (session frame 500)") != std::string::npos,
              ("the control without a still moment: CHECK, said: " + nl).c_str());
        // The still count of a pair is the steady rule's.
        std::vector<UpSteadyTexel> texels(10, UpSteadyTexel{0.5f, 0.5f, 0.02f, 0.5f, 0.5f, 0.03f});
        texels[3].vB = 0.4f;
        check(up_steady_still(texels) == 9, "a pair's still texels: the steady rule's (one moving left out)");
    }
    // 0.9.12, dlss-focus: the focus views evaluated in 95% of the frames their eyes were, at least.
    {
        UpEvalTally v[4];
        v[0].evals = v[1].evals = 1000;
        v[2].evals = v[3].evals = 998;
        UpFocusModes m;
        m.add(1, 1.0);  // (DLSS, DLAA)
        bool fp = false, fc = true;
        const std::string ok = up_gate_focus(v, m, true, "", fp);
        v[2].evals = 449;  // (the owner's session: the focus views evaluated where W4 replayed only)
        v[3].evals = 449;
        const std::string low = up_gate_focus(v, m, true, "", fc);
        std::printf("    %s\n    %s\n", ok.c_str(), low.c_str());
        check(fp && ok.find("focus_evals=1996/2000 -> PASS") != std::string::npos && !fc &&
                  low.find("focus_evals=898/2000 -> CHECK (the focus views evaluated in under 95% of the frames "
                           "their eyes were)") != std::string::npos,
              "dlss-focus: focus_evals with the eyes' count; under 95% a CHECK");
    }
    // dlaa / focus / fsr lines.
    UpEvalTally t[4];
    t[0].evals = t[1].evals = 100;
    t[2].evals = 50;
    t[2].refused = 3;
    std::string why;
    up_gate_dlaa(t, 0.8, 4, true, "", pass);
    check(pass, "dlaa: evaluations, none failed: PASS");
    t[1].failed = 1;
    up_gate_dlaa(t, 0.8, 4, true, "", pass);
    check(!pass, "dlaa control: a failed evaluation is a CHECK");
    const std::string fsr = up_gate_fsr(t, true, pass);
    check(!pass && fsr.find("FSR never chosen this session") != std::string::npos, ("fsr: " + fsr).c_str());
}

void hud_shaders() {
    FgenUiShaders s;
    int a = 0x10, b = 0x20, other = 0x30;
    const void* A = &a;
    const void* B = &b;
    const void* O = &other;
    // The learned shader (A) and, from frame 3 on, B too; they alternate as the pass's last draw.
    uint64_t found[2] = {};
    for (int frame = 0; frame < 20; ++frame) {
        for (const void* ps : {O, frame % 2 ? B : A, frame >= 3 ? (frame % 2 ? A : B) : O}) {
            const bool readsUi = ps != O;
            int k = s.find(ps);
            if (k < 0) {
                s.learn(ps, readsUi);
                k = readsUi ? 1 : 0;
            }
            if (k == 1 && readsUi) ++found[ps == A ? 0 : 1];
        }
    }
    check(found[0] == 19 && found[1] == 18 && s.huds == 2 && s.find(O) == 0,
          "two HUD shaders alternating: both found every frame they draw, the other shader not");
    // The control: 0.9.9's single learned shader finds B's draws never.
    uint64_t single = 0;
    for (int frame = 0; frame < 20; ++frame) single += frame % 2 ? 0 : 1;
    check(single < 20, "control: one learned shader misses the frames it isn't the one drawn");
    float box[6] = {kFgenBoxDefault[0], kFgenBoxDefault[1], kFgenBoxDefault[2],
                    kFgenBoxDefault[3], kFgenBoxDefault[4], kFgenBoxDefault[5]};
    FgenMap m;
    const std::string head = fgen_map_lines(m, box, false, 1).front();
    check(kFgenBoxDefault[0] == 1.45f && kFgenBoxDefault[1] == 1.45f && kFgenBoxDefault[4] == 1.5f &&
              head.find("left 1.45 right 1.45") != std::string::npos &&
              head.find("0.9.11 changed it: left and right 1.45 m, were 0.90") != std::string::npos,
          ("the head box default 1.45 m to either side, said in the map's header: " + head).c_str());
}

CarsDraw car_draw(uintptr_t vb, uintptr_t ib, uint32_t count, uint32_t start, uintptr_t object, uint32_t maps,
                  bool car) {
    CarsDraw d;
    d.vb = vb;
    d.ib = ib;
    d.count = count;
    d.start = start;
    d.object = object;
    d.objectMaps = maps;
    d.cbs.push_back({0, 0, kCarsCameraBytes, 0x100, 0});
    d.cbs.push_back({0, 1, kCarsObjectBytes, object, maps});
    if (car) d.cbs.push_back({0, 5, 512, 0x500, maps});  // a car's own buffer (512 bytes: several matrices fit)
    return d;
}

void cars() {
    // Frame N: scenery (20 draws), the player's car (3 parts), two cars of one model sharing their buffers (3 parts each).
    std::vector<CarsDraw> a, b;
    uint32_t maps = 0;
    for (int i = 0; i < 20; ++i) a.push_back(car_draw(0x1000 + i, 0x2000 + i, 300, 0, 0x80, ++maps, false));
    for (int p = 0; p < 3; ++p)
        a.push_back(car_draw(0x3000, 0x4000, 5000 + p, p * 6000, 0x80, ++maps, true));  // the player's car
    for (int c = 0; c < 2; ++c)
        for (int p = 0; p < 3; ++p)
            a.push_back(car_draw(0x5000, 0x6000, 4000 + p, p * 5000, 0x80, ++maps, true));  // one model, two cars
    // Frame N + 1: the same, the shared model's parts drawn in another order.
    for (int i = 0; i < 20; ++i) b.push_back(car_draw(0x1000 + i, 0x2000 + i, 300, 0, 0x80, ++maps, false));
    for (int p = 0; p < 3; ++p) b.push_back(car_draw(0x3000, 0x4000, 5000 + p, p * 6000, 0x80, ++maps, true));
    for (int c = 0; c < 2; ++c)
        for (int p = 2; p >= 0; --p) b.push_back(car_draw(0x5000, 0x6000, 4000 + p, p * 5000, 0x80, ++maps, true));
    const std::vector<CarsGroup> g = cars_groups(a, CarsId::Mesh);
    uint64_t carGroups = 0, rewrites = 0;
    for (const CarsGroup& x : g) {
        carGroups += x.car;
        rewrites += x.rewrites;
    }
    check(g.size() == 26 && carGroups == 6 && rewrites == 3,
          "cars: groups by mesh (20 scenery, 3 player parts, 3 shared-model parts), the shared ones' buffer rewritten "
          "between their two cars' draws");
    const CarsFollow mesh = cars_follow(a, b, CarsId::Mesh, true), order = cars_follow(a, b, CarsId::Order, true);
    check(mesh.found == 3 && mesh.ambiguous == 3 && mesh.lost == 0,
          "cars follow by mesh: the player's parts found, the shared model's ambiguous (two cars, one mesh)");
    check(order.found < mesh.found + mesh.ambiguous && order.lost > 0,
          "cars follow by order (control): parts drawn in another order are lost");
    // The player's car moves with the camera; another car passes at 30 m/s; a sign stands still.
    std::vector<CarsObject> objs = {{1, {10, 0, 0}, {10, 1, 0.5f}, false}, {1, {11, 0, 0}, {11, 1, 0.5f}, true},
                                    {2, {40, 0, 0}, {10, 1, 0.5f}, false}, {2, {40.5f, 0, 0}, {11, 1, 0.5f}, true},
                                    {3, {50, 0, 5}, {10, 1, 0.5f}, false}, {3, {50, 0, 5}, {11, 1, 0.5f}, true}};
    const std::vector<CarsSpeed> sp = cars_speeds(objs, 1.0 / 60);
    check(sp.size() == 3 && sp[0].own && !sp[1].own && std::fabs(sp[1].speed - 30) < 0.01 && sp[2].speed < 0.01 &&
              std::fabs(sp[0].speed - 60) < 0.01 && sp[0].relSpeed < 0.01,
          "cars speeds: the player's car (1.1 m, moving with the camera), another at 30 m/s, a still object");
    bool second = false;
    check(cars_census_frame(900, second) == 0 && !second && cars_census_frame(1801, second) == 1 && second &&
              cars_census_frame(1000, second) < 0,
          "cars census frames: 900/901, 1800/1801, ...; none between");
}

// 0.9.12, the census's second version on fake draws: a static track, the player's car (its own model, wheels spinning),
// three other cars of one model (shared meshes, wheels with their own spinning matrices), a sign drawn elsewhere in the
// order the second frame. Checked: the classes, the draw-time rule, the cars' clusters, the cost numbers; controls: the
// camera's motion left out (the player's car reads as another), a static draw with the cars' pixel shader (no strict
// rule on it).
struct FakeScene {
    std::vector<CarsDraw> a, b;
    std::vector<CarsWorld> wa, wb;
};
CarsWorld world_at(double x, double y, double z, double spin) {
    CarsWorld w;
    w.ok = true;
    const double c = std::cos(spin), s = std::sin(spin);
    const double r[9] = {1, 0, 0, 0, c, -s, 0, s, c};
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 3; ++k) w.m[4 * j + k] = static_cast<float>(r[j * 3 + k]);
    w.m[3] = static_cast<float>(x);
    w.m[7] = static_cast<float>(y);
    w.m[11] = static_cast<float>(z);
    w.m[15] = 1;
    return w;
}
CarsDraw fake_draw(uintptr_t vb, uint32_t count, uint32_t start, uint64_t ps, uint32_t stride, bool car,
                   uint32_t maps) {
    CarsDraw d;
    d.vb = vb;
    d.ib = vb + 1;
    d.count = count;
    d.start = start;
    d.vs = 0x11;
    d.ps = ps;
    d.stride = stride;
    d.om = 6;
    d.object = 0x80;
    d.objectMaps = maps;
    d.doubled = true;
    d.cbs.push_back({0, 0, kCarsCameraBytes, 0x100, 0});
    d.cbs.push_back({0, 1, kCarsObjectBytes, 0x80, maps});
    if (car) d.cbs.push_back({0, 5, 512, 0x500, maps});  // the cars' flex buffer (8 matrix blocks)
    return d;
}
FakeScene fake_scene(double dt, bool carPsOnSign) {
    FakeScene s;
    const double camSpeed = 30, otherSpeed = 25, r = 0.33;
    uint32_t maps = 0;
    for (int f = 0; f < 2; ++f) {
        std::vector<CarsDraw>& d = f ? s.b : s.a;
        std::vector<CarsWorld>& w = f ? s.wb : s.wa;
        const double t = f * dt, camZ = camSpeed * t;
        const auto add = [&](CarsDraw x, const CarsWorld& m) {
            x.world = static_cast<int32_t>(w.size());
            w.push_back(m);
            d.push_back(x);
        };
        CarsDraw sign = fake_draw(0x9000, 600, 0, carPsOnSign ? 0xC : 0xA, 32, false, ++maps);
        const CarsWorld signAt = world_at(-6, 2, 40, 0);
        for (int i = 0; i < 40; ++i) {  // the track (the sign the 11th draw the first frame, the last the second)
            if (f == 0 && i == 10) add(sign, signAt);
            add(fake_draw(0x1000 + 16 * i, 900 + i, 0, 0xA, 32, false, ++maps), world_at(i * 7.0, 0, i * 3.0, 0));
        }
        // The player's car: its body and four wheels around the head, moving with it.
        add(fake_draw(0x3000, 12000, 0, 0xC, 48, true, ++maps), world_at(0, 0.3, camZ + 0.5, 0));
        for (int k = 0; k < 4; ++k)
            add(fake_draw(0x3100, 1500, 0, 0xC, 48, true, ++maps),
                world_at(k & 1 ? 0.8 : -0.8, 0.33, camZ + (k & 2 ? 1.8 : -0.9), camSpeed * t / r));
        // Three other cars of one model (the same meshes), wheels spinning, moving slower than the player.
        for (int c = 0; c < 3; ++c) {
            const double z0 = c == 0 ? 10 : c == 1 ? 20 : 50, z = z0 + otherSpeed * t, x = 3.0;
            add(fake_draw(0x5000, 15000, 0, 0xC, 48, true, ++maps), world_at(x, 0.3, z, 0));
            for (int k = 0; k < 4; ++k)
                add(fake_draw(0x5100, 1500, 0, 0xC, 48, true, ++maps),
                    world_at(x + (k & 1 ? 0.8 : -0.8), 0.33, z + (k & 2 ? 1.3 : -1.3), otherSpeed * t / r + k));
        }
        if (f == 1) add(sign, signAt);  // (every draw after the sign's old place one earlier: order keys break)
    }
    return s;
}

void cars_motion() {
    const double dt = 1.0 / 60;
    FakeScene s = fake_scene(dt, false);
    CarsPairIn in;
    in.a = s.a;
    in.b = s.b;
    in.eye1 = s.b;
    in.wa = s.wa;
    in.wb = s.wb;
    in.camA[1] = in.camB[1] = 1.0f;
    in.camA[2] = 0;
    in.camB[2] = static_cast<float>(30 * dt);
    in.camOk = true;
    in.dt = dt;
    const CarsPairOut o = cars_pair(in);
    char what[600];
    std::snprintf(what, sizeof(what),
                  "cars motion: classes static=%llu own=%llu other=%llu unknown=%llu (41, 5, 15, 0); followed by "
                  "order %llu (0), mesh %llu (42), k-th of its mesh %llu (19: the shared model's parts and the "
                  "player's wheels), not %llu",
                  static_cast<unsigned long long>(o.cls[0]), static_cast<unsigned long long>(o.cls[1]),
                  static_cast<unsigned long long>(o.cls[2]), static_cast<unsigned long long>(o.cls[3]),
                  static_cast<unsigned long long>(o.by[0]), static_cast<unsigned long long>(o.by[1]),
                  static_cast<unsigned long long>(o.by[2]), static_cast<unsigned long long>(o.by[3]));
    check(o.cls[0] == 41 && o.cls[1] == 5 && o.cls[2] == 15 && o.cls[3] == 0 && o.by[0] == 0 && o.by[1] == 42 &&
              o.by[2] == 19 && o.by[3] == 0,
          what);
    // Control: mesh + draw order (the first census's identity) pairs the player's wheels, shifted by one draw, with
    // their neighbours: their translations then differ by a wheel's spacing (they would read as moving).
    {
        uint64_t misread = 0;
        for (size_t j = 0; j < in.b.size() && j < in.a.size(); ++j)
            if (in.b[j].vb == 0x3100 && cars_key(in.a[j], CarsId::Order, j) == cars_key(in.b[j], CarsId::Order, j)) {
                double ta[3], tb[3];
                cars_translation(in.wa[in.a[j].world], ta);
                cars_translation(in.wb[in.b[j].world], tb);
                misread += std::fabs(tb[0] - ta[0]) > 0.5 || std::fabs(tb[2] - ta[2] - 0.5) > 0.5;
            }
        check(misread > 0,
              "control: mesh + draw order pairs the player's wheels shifted by one draw with another wheel");
    }
    const CarsRule* best = cars_best_rule(o, false);
    std::snprintf(what, sizeof(what),
                  "cars rule: the best strict rule (%s, %llu values) marks %llu of 15 other draws, %llu static",
                  best ? cars_kind_name(best->kind) : "none", static_cast<unsigned long long>(best ? best->values : 0),
                  static_cast<unsigned long long>(best ? best->otherCovered : 0),
                  static_cast<unsigned long long>(best ? best->staticCovered : 0));
    check(best && best->otherCovered == 15 && best->staticCovered == 0, what);
    uint64_t psOnly = 0, cbOnly = 0;
    for (const CarsRule& r : o.rules)
        if (!r.loose) {
            psOnly += r.kind == CarsKind::Ps && r.values == 1 && r.otherCovered == 15 && r.ownCovered == 5;
            cbOnly += r.kind == CarsKind::Cb && r.values == 1 && r.otherCovered == 15 && r.staticCovered == 0;
        }
    check(psOnly == 1 && cbOnly == 1,
          "cars rule: the cars' pixel shader (one value) and their 512-byte buffer at vs b5 each mark all 15 other "
          "draws and the player's 5, no static one");
    bool clusters = o.cars.size() == 3 && o.nearCars == 2 && o.farCars == 1 && o.nearDraws == 10 && o.farDraws == 5;
    double worstRate = 0;
    const double wheel = 25 / 0.33;
    for (const CarsCar& c : o.cars) {
        clusters = clusters && c.draws == 5 && c.matrices == 5 && c.rotating == 4 && std::fabs(c.speed - 25) < 0.05;
        worstRate = std::max(worstRate, std::fabs(c.maxRate - wheel));
    }
    std::snprintf(what, sizeof(what),
                  "cars clusters: %zu cars (3), near %llu / far %llu, 5 draws, 5 matrices and 4 parts rotating each at "
                  "25 m/s; the wheels' rate against the body off by %.3f rad/s of %.1f; nearest %.1f m",
                  o.cars.size(), static_cast<unsigned long long>(o.nearCars),
                  static_cast<unsigned long long>(o.farCars), worstRate, wheel, o.cars.empty() ? 0.0 : o.cars[0].dist);
    check(clusters && worstRate < wheel * 0.01 && !o.cars.empty() && std::fabs(o.cars[0].dist - 10.35) < 0.2, what);
    const bool skin =
        o.skins.size() == 1 && o.skins[0].own == 5 && o.skins[0].other == 15 && (o.skins[0].value & 0xffffffffu) == 512;
    check(skin && o.otherIndices == 3 * (15000 + 4 * 1500) && o.otherContents == 15 && o.otherEye1Same == 15 &&
              o.otherDoubled == 15,
          "cars cost: 15 other draws, their indices, 15 distinct per-object contents, eye 1 and the focus view the "
          "same draws; the 512-byte flex buffer reported for the moving draws");
    CarsMotionTally tally;
    tally.pairs = 3;
    tally.otherDraws = {15, 3, 40};
    check(tally.text().find("min 3 median 15 max 40") != std::string::npos, "cars tally: min, median, max");
    // Control: the camera's own motion left out: the player's car moves against the camera and reads as another.
    CarsPairIn still = in;
    still.camB[2] = 0;
    const CarsPairOut sc = cars_pair(still);
    check(sc.cls[1] == 0 && sc.cls[2] == 20, "control: without the camera's motion the player's car reads as another");
    // Control: a static draw with the cars' pixel shader: the pixel shader is no strict rule any more.
    FakeScene s2 = fake_scene(dt, true);
    CarsPairIn in2 = in;
    in2.a = s2.a;
    in2.b = s2.b;
    in2.eye1 = s2.b;
    in2.wa = s2.wa;
    in2.wb = s2.wb;
    const CarsPairOut o2 = cars_pair(in2);
    uint64_t psStrict = 0;
    for (const CarsRule& r : o2.rules)
        if (!r.loose && r.kind == CarsKind::Ps) psStrict = r.otherCovered;
    check(psStrict == 0 && o2.cls[2] == 15, "control: the cars' pixel shader on a static sign: no strict rule on it");
    // A missing copy reads unknown.
    CarsPairIn miss = in;
    miss.wb[miss.b[45].world].ok = false;
    check(cars_pair(miss).cls[3] == 1, "a draw without its copy: unknown");
}

}  // namespace

// 0.9.13: W3's scene compare reads the room at the unjittered place of the eye's pixel. A point at eye pixel 500 + 0.3
// (unjittered) is drawn at 500.3 + jE in the eye and, the box at 400..600 on the eye drawn 280 wide, at
// (100.3 / 200) x 280 + jF in the focus view; the shifted uv of the eye pixel where it shows must land there.
void scene_shift() {
    const float eyeJ[2] = {0.4f, -0.3f}, focusJ[2] = {-0.25f, 0.45f}, f[4] = {400, 300, 200, 160};
    const float fvW = 280, fvH = 224;
    float uv[2];
    up_scene_compare_shift(eyeJ, focusJ, f, fvW, fvH, uv);
    const double ux = 500.3, uy = 380.7;                // the point, unjittered eye pixels
    const double ex = ux + eyeJ[0], ey = uy + eyeJ[1];  // where the eye shows it
    const double bx = ((ex - f[0]) / f[2] + uv[0]) * fvW, by = ((ey - f[1]) / f[3] + uv[1]) * fvH;  // where B is read
    const double wantX = (ux - f[0]) / f[2] * fvW + focusJ[0], wantY = (uy - f[1]) / f[3] * fvH + focusJ[1];
    char what[200];
    std::snprintf(what, sizeof(what), "scene compare shift: B read at %.4f,%.4f, the point drawn at %.4f,%.4f", bx, by,
                  wantX, wantY);
    check(std::fabs(bx - wantX) < 1e-3 && std::fabs(by - wantY) < 1e-3, what);
    const float zero[2] = {0, 0};
    up_scene_compare_shift(zero, zero, f, fvW, fvH, uv);
    check(uv[0] == 0 && uv[1] == 0, "scene compare shift: none without jitter");
}

// 0.9.13, the meshes' bounds: a vertex buffer of 44-byte vertices (POSITION float3 at byte 0, the rest something else),
// a 16-bit index range using a part of it with a base vertex; a car of a body and a wheel spinning about its axle.
void mesh_bounds() {
    const uint32_t stride = 44;
    std::vector<uint8_t> vb(stride * 12, 0xcd);
    const float pts[12][3] = {{-1, 0, -2},
                              {1, 0.5f, 2},
                              {0.2f, 1.2f, 0},
                              {-0.5f, 0.1f, 1},  // vertices 0-3: unused
                              {-0.9f, 0.1f, -2.2f},
                              {0.9f, 1.3f, 2.3f},
                              {0, 0.5f, 0},
                              {0.1f, 0.2f, -1},  // 4-7: the range
                              {9, 9, 9},
                              {-9, -9, -9},
                              {0, 0, 0},
                              {0, 0, 0}};  // 8-11: unused
    for (int i = 0; i < 12; ++i) std::memcpy(vb.data() + i * stride, pts[i], 12);
    const uint16_t idx[6] = {0, 1, 2, 2, 3, 0};  // + base vertex 4: vertices 4-7
    std::vector<uint8_t> ib(sizeof(idx));
    std::memcpy(ib.data(), idx, sizeof(idx));
    const CarsBounds b = cars_mesh_bounds(vb.data(), vb.size(), 0, stride, 0, ib.data(), ib.size(), false, 4, 0, 6);
    check(b.ok && b.vertices == 6 && close_to(b.mn[0], -0.9, 1e-6) && close_to(b.mx[0], 0.9, 1e-6) &&
              close_to(b.mn[1], 0.1, 1e-6) && close_to(b.mx[1], 1.3, 1e-6) && close_to(b.mn[2], -2.2, 1e-6) &&
              close_to(b.mx[2], 2.3, 1e-6),
          "mesh bounds: the index range's vertices only (base vertex added), POSITION at byte 0 of 44");
    const CarsBounds whole = cars_mesh_bounds(vb.data(), vb.size(), 0, stride, 0, nullptr, 0, false, 0, 4, 4);
    check(whole.ok && close_to(whole.mx[2], 2.3, 1e-6), "mesh bounds: a draw without indices, its vertex range");
    std::vector<uint8_t> bad = vb;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(bad.data() + 5 * stride, &nan, 4);
    check(!cars_mesh_bounds(bad.data(), bad.size(), 0, stride, 0, ib.data(), ib.size(), false, 4, 0, 6).ok,
          "mesh bounds: a position that isn't a float3 refused");
    check(!cars_mesh_bounds(vb.data(), vb.size(), 0, stride, 0, ib.data(), ib.size(), false, 9, 0, 6).ok,
          "mesh bounds: an index past the vertex buffer refused");
    // A car: the body (identity at 10, 0, 20) and a wheel (its own matrix: at the body's front left, turned 0.5 rad
    // about its axle, x) whose mesh is 0.66 m across and 0.25 m wide; a second frame on, the car at 30 m/s, the
    // wheel turned 30 / 0.33 rad/s for a frame at 90 Hz more (under half a turn: the angle between two frames is read
    // without aliasing).
    const auto world = [](double angle, double tx, double ty, double tz) {
        CarsWorld w;
        w.ok = true;
        const double c = std::cos(angle), s = std::sin(angle);
        const double r[9] = {1, 0, 0, 0, c, -s, 0, s, c};
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) w.m[4 * j + k] = static_cast<float>(r[3 * j + k]);
        w.m[3] = static_cast<float>(tx), w.m[7] = static_cast<float>(ty), w.m[11] = static_cast<float>(tz);
        w.m[15] = 1;
        return w;
    };
    const double dt = 1.0 / 90, speed = 30, radius = 0.33, spin = speed / radius;
    CarsPairIn in;
    in.dt = dt;
    in.wa = {world(0, 10, 0, 19.67), world(0.5, 10.8, 0.33, 21.17)};
    in.wb = {world(0, 10, 0, 20), world(0.5 + spin * dt, 10.8, 0.33, 21.5)};
    CarsDraw body, wheel;
    body.vb = 1, body.count = 30000, body.world = 0;
    wheel.vb = 2, wheel.count = 3000, wheel.world = 1;
    in.b = {body, wheel};
    CarsPairOut o;
    for (size_t i = 0; i < 2; ++i) {
        CarsMoved m;
        m.b = i;
        m.cls = CarsClass::Other;
        cars_rotation(in.wa[i], m.rotA);
        cars_rotation(in.wb[i], m.rotB);
        o.moved.push_back(m);
    }
    std::unordered_map<uint64_t, CarsBounds> meshes;
    CarsBounds bb, wb;
    const double bmn[3] = {-0.95, 0, -2.3}, bmx[3] = {0.95, 1.2, 2.3}, wmn[3] = {-0.125, -0.33, -0.33},
                 wmx[3] = {0.125, 0.33, 0.33};
    bb.add(bmn);
    bb.add(bmx);
    wb.add(wmn);
    wb.add(wmx);
    meshes[cars_key(body, CarsId::Mesh, 0)] = bb;
    meshes[cars_key(wheel, CarsId::Mesh, 0)] = wb;
    const CarsCarBounds c = cars_car_bounds(in, o, {0, 1}, speed, meshes);
    char what[300];
    std::snprintf(what, sizeof(what),
                  "car bounds: body %.2fx%.2fx%.2f from %u meshes, groups %u, wheels %u: diameter %.3f width %.3f, "
                  "speed/spin radius %.3f",
                  c.body.extent(0), c.body.extent(1), c.body.extent(2), c.meshes, c.groups, c.wheels, c.wheelD,
                  c.wheelW, c.wheelR);
    // (the wheel inside the body's box here: the body-space box the body's)
    check(c.meshes == 2 && c.groups == 2 && c.wheels == 1 && close_to(c.wheelD, 0.66, 1e-6) &&
              close_to(c.wheelW, 0.25, 1e-6) && close_to(c.wheelR, radius, 1e-3) &&
              close_to(c.body.extent(0), 1.9, 1e-5) && close_to(c.body.mx[2], 2.3, 1e-5),
          what);
}

void flicker_keys() {
    const UpscaleSettings d = upscale_settings(1, 0);
    const UpVariant v = up_keys_variant(d);
    check(d.jitter && !d.jitterAlways && d.clamp == 0 && d.depth == 0 && d.eyes && d.focus && !d.ab && d.maskInputs &&
              !d.measure && v.jitterEyes && v.jitterFocus && v.eyes && v.focus && !v.off && v.maskDrawn && v.maskInputs,
          "the keys' defaults: as before (jitter, sample 0, both evaluated, no clamp, no cycle, no measure) but the "
          "mask's "
          "hole repaired");
    check(upscale_eyes_switch("", -1) == -1 && upscale_eyes_switch("", 0) == 0 && upscale_eyes_switch("1", 0) == 1 &&
              upscale_eyes_switch("0", -1) == 0 && upscale_eyes_switch("0", 1) == 0 && upscale_eyes_switch("x", 0) == 0,
          "the eyes' switch: the player's [dlss] periphery where the launch has it, else ac_upscale_eyes");
    const UpscaleSettings k = upscale_settings(1, 0, 0, 1, 16, 2, 0, 1, 0, 0, 1);
    const UpVariant kv = up_keys_variant(k);
    check(!k.jitter && k.jitterAlways && k.clamp == 16 && k.depth == 2 && !k.eyes && k.focus && !k.maskInputs &&
              k.measure && !kv.jitterEyes && !kv.jitterFocus && !kv.eyes && kv.focus && !kv.maskInputs,
          "the keys read: jitter 0, always 1, clamp 16, depth 2, eyes 0, mask inputs 0, measure 1");
    check(upscale_settings(1, 0, -1, -1, -1, 3).depth == 3 && upscale_settings(1, 0, -1, -1, -1, 5).depth == 0 &&
              upscale_settings(1, 0, -1, -1, -1, -1, -1, -1, 1).measure,
          "an unknown depth mode is sample 0; the cycle turns the measure on");
    // The cycle: A..K, 600 frames each, then again; every switch a change of input (a reset).
    std::string order;
    int switches = 0;
    UpscaleSettings ab = upscale_settings(1, 0, -1, -1, -1, -1, -1, -1, 1);
    UpVariant last = up_variant(ab, 0);
    for (uint64_t f = 0; f < kUpAbFrames * (kUpAbPhases + 2); ++f) {
        const UpVariant now = up_variant(ab, f);
        if (up_ab_starts(f)) order += now.letter;
        if (f && !up_variant_same_input(now, last)) ++switches;
        last = now;
    }
    const UpVariant G = up_ab_variant(6), Hv = up_ab_variant(7), I = up_ab_variant(8), J = up_ab_variant(9),
                    K = up_ab_variant(10), A = up_ab_variant(0), D = up_ab_variant(3), E = up_ab_variant(4),
                    F = up_ab_variant(5), B = up_ab_variant(1), C = up_ab_variant(2);
    char what[300];
    std::snprintf(what, sizeof(what), "the cycle: phases in order %s, %d changes of input over %d switches",
                  order.c_str(), switches, kUpAbPhases + 1);
    check(order == "ABCDEFGHIJKLMNAB" && switches == kUpAbPhases + 1 && up_ab_phase(kUpAbFrames - 1) == 0 &&
              up_ab_phase(kUpAbFrames) == 1 && up_ab_phase(kUpAbFrames * kUpAbPhases) == 0,
          what);
    check(!A.maskInputs && A.maskDrawn && B.clamp == 16 && C.clamp == 64 && D.depth == 1 && E.depth == 2 &&
              !F.jitterEyes && !F.jitterFocus && F.eyes && G.off && !G.eyes && !G.focus && !G.jitterEyes && Hv.eyes &&
              !Hv.focus && !Hv.jitterFocus && Hv.jitterEyes && !I.eyes && I.focus && !I.jitterEyes && !J.maskDrawn &&
              K.maskInputs && !B.maskInputs && up_ab_variant(11).depth == 3 && up_ab_variant(12).jitterScale == 0.5f &&
              up_ab_variant(12).jitterEyes && A.jitterScale == 1.0f,
          "each phase's variant: A today's (the hole as drawn), B/C clamp 16/64, D/E depth nearest of 4 / 3x3, F no "
          "jitter, G off, H eyes only, I focus views only, J no mask, K the hole repaired, L depth the farthest, M "
          "half the "
          "jitter");
    // 0.9.16: N bypasses the mod's path (as ac_upscale=0); the list and the frames from the keys, in the order given.
    {
        const UpVariant N = up_ab_variant(13);
        UpscaleSettings l = ab;
        const std::string phases = "gNa";
        upscale_ab_keys(l, &phases, 100, 1, 30, 40);
        std::string o2;
        int places = 0;
        for (uint64_t f = 0; f < 100 * 7; ++f)
            if (up_ab_starts(f, &l)) {
                o2 += up_variant(l, f).letter;
                places = places * 10 + up_ab_slot(f, &l) + 1;
            }
        UpscaleSettings bad = ab;
        const std::string none = "xyz";
        upscale_ab_keys(bad, &none, 5, -1, 90, -1);
        std::snprintf(what, sizeof(what),
                      "ac_upscale_ab_phases gNa, frames 100: %s, places %d; the list %s; N bypass %d off %d; a list of "
                      "no letter: %s (bad %d), frames %llu, marker x %.0f",
                      o2.c_str(), places, up_ab_list_text(l).c_str(), N.bypass, N.off, up_ab_list_text(bad).c_str(),
                      bad.abListBad, static_cast<unsigned long long>(up_ab_frames(&bad)), bad.markerX);
        check(o2 == "GNAGNAG" && places == 1231231 && up_ab_list_text(l) == "GNA" && l.marker && l.markerX == 30 &&
                  l.markerY == 40 && N.bypass && N.off && !N.eyes && !N.focus && !up_variant_same_input(N, G) &&
                  bad.abListBad && up_ab_list_text(bad) == "ABCDEFGHIJKLMN" && up_ab_frames(&bad) == kUpAbFrames &&
                  bad.markerX == 35 && !bad.marker,
              what);
    }
    // ac_jitter_always's own sequence: 16 phases within half a pixel, not all zero.
    float sx = 0, sy = 0, mx = 0;
    for (uint64_t f = 0; f < kUpOwnPhases; ++f) {
        float jx, jy;
        up_own_jitter(f, jx, jy);
        sx += jx, sy += jy;
        mx = std::max(mx, std::max(std::fabs(jx), std::fabs(jy)));
    }
    check(mx <= 0.5f && mx > 0.2f && std::fabs(sx) < 1.0f && std::fabs(sy) < 1.0f,
          "ac_jitter_always's own sequence: Halton 2, 3 within half a pixel, centred");
    // The rectangles a focus view hands: scale 1 and 0.5 the same pixels; a viewport off the pixel grid the control.
    const float fv1[4] = {2603, 0, 1298, 1042}, fv05[4] = {2603, 0, 650, 522}, fvOff[4] = {2603.5f, 0, 1298, 1042};
    const std::string r1 = up_rects_agree(up_focus_rects(fv1, 1298, 1042)),
                      r05 = up_rects_agree(up_focus_rects(fv05, 1298, 1042)),
                      rOff = up_rects_agree(up_focus_rects(fvOff, 1298, 1042));
    check(r1.find("the same pixels") == 0 && r05.find("the same pixels (colour, depth and vectors 650x522") == 0 &&
              rOff.find("MISMATCH") == 0,
          ("the rectangles: scale 1 " + r1 + "; 0.5 " + r05 + "; control (a viewport at x 2603.5) " + rOff).c_str());
}

// The measure's reference on synthetic pictures (linear HDR, the level 20 as the game's means).
void measure_ref() {
    const int w = 96, h = 64;
    const float level = 20.0f;
    UmGeometry g;
    g.w = g.inW = w;
    g.h = g.inH = h;
    g.focus[0] = 32, g.focus[1] = 16, g.focus[2] = 32, g.focus[3] = 24;
    std::vector<float> in(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {  // a grey road with a darker barrier band (an edge at row 40)
            float* p = &in[(static_cast<size_t>(y) * w + x) * 4];
            const float v = y < 40 ? 18.0f : 6.0f;
            p[0] = p[1] = p[2] = v;
            p[3] = 1;
        }
    std::vector<uint8_t> mask0, mask1;
    const UmFrame clean = um_measure_ref(in, in, g, level, nullptr, nullptr, nullptr, &mask0);
    std::vector<float> out = in;
    // A 1-pixel beige line along row 30 (inside the grey road, where the input has no edge), x 10..80: the grey's
    // luminance, a beige hue.
    for (int x = 10; x <= 80; ++x) {
        float* p = &out[(static_cast<size_t>(30) * w + x) * 4];
        const float k = 18.0f / (0.2126f * 1.2f + 0.7152f * 1.0f + 0.0722f * 0.55f);
        p[0] = 1.2f * k, p[1] = 1.0f * k, p[2] = 0.55f * k;
    }
    // A bright light in both (a headlight: 40 x the level over 3x3 at 70, 50).
    for (int y = 49; y <= 51; ++y)
        for (int x = 69; x <= 71; ++x)
            for (std::vector<float>* pic : {&in, &out}) {
                float* p = &(*pic)[(static_cast<size_t>(y) * w + x) * 4];
                p[0] = p[1] = p[2] = 800.0f;
            }
    std::vector<float> mv(static_cast<size_t>(w) * h * 2, 0.0f);
    const UmFrame line = um_measure_ref(out, in, g, level, &mv, &mask0, nullptr, &mask1);
    // The same output again: the line was there the frame before (no flash).
    const UmFrame again = um_measure_ref(out, in, g, level, &mv, &mask1, nullptr, nullptr);
    char what[700];
    std::snprintf(
        what, sizeof(what),
        "the measure: a clean frame fc %u fl %u o15 %u lines %u; a beige line fc %u fl %u o15 %u o3 %u lines_h "
        "%u lines_v %u flashes %u (longest horizontal %u px at row %u from %u, zone %s); the next frame's "
        "flashes %u; the bright light in both: max out/in %.2f",
        clean.total(kUmFcS), clean.total(kUmFlS), clean.total(kUmO1), clean.total(kUmHTiles), line.total(kUmFcS),
        line.total(kUmFlS), line.total(kUmO1), line.total(kUmO2), line.total(kUmHTiles), line.total(kUmVTiles),
        line.total(kUmFlash), line.hRun[kUmZRest] >> 24, (line.hRun[kUmZRest] >> 12) & 4095, line.hRun[kUmZRest] & 4095,
        um_zone_name(kUmZRest), again.total(kUmFlash), line.maxRatio);
    check(clean.total(kUmFcS) == 0 && clean.total(kUmFlS) == 0 && clean.total(kUmO1) == 0 &&
              clean.total(kUmHTiles) == 0 && line.total(kUmFcS) == 71 && line.total(kUmFlS) == 0 &&
              line.total(kUmO1) == 0 && line.total(kUmO2) == 0 && line.total(kUmHTiles) >= 2 &&
              line.total(kUmVTiles) == 0 && line.total(kUmFlash) == 71 && again.total(kUmFlash) == 0 &&
              line.maxRatio < 1.01f,
          what);
    // Zones: the line crosses the focus rectangle (x 32..64, rows 16..40): its pixels inside it (x 40..55), on its edge
    // (x 24..39, 56..71: 8 px either side of x 32 and 64) and near it outside (x 10..23, 72..80).
    std::snprintf(what, sizeof(what), "the zones: the line's pixels inside %u, on the focus edge %u, near %u, rest %u",
                  line.c[kUmZInside][kUmFcS], line.c[kUmZEdge][kUmFcS], line.c[kUmZNear][kUmFcS],
                  line.c[kUmZRest][kUmFcS]);
    check(line.c[kUmZInside][kUmFcS] == 16 && line.c[kUmZEdge][kUmFcS] == 32 && line.c[kUmZNear][kUmFcS] == 23 &&
              line.c[kUmZRest][kUmFcS] == 0,
          what);
    // The control: the output's line brighter (overshoot) is counted as overshoot too.
    std::vector<float> bright = in;
    for (int x = 10; x <= 80; ++x) {
        float* p = &bright[(static_cast<size_t>(30) * w + x) * 4];
        p[0] = p[1] = p[2] = 80.0f;
    }
    const UmFrame over = um_measure_ref(bright, in, g, level, nullptr, nullptr, nullptr, nullptr);
    check(over.total(kUmO1) == 71 && over.total(kUmO2) == 71 && over.total(kUmFlS) == 71 && over.total(kUmFcS) == 0,
          "control: a bright grey line is overshoot and foreign_luma, not foreign_chroma");
    UmTally t;
    t.add(line);
    bool pass = true;
    const std::string gl = um_gate_line('A', "eye0", t, false, pass);
    UmTally z;
    z.add(clean);
    bool zp = false;
    const std::string gz = um_gate_line('G', "eye0", z, true, zp);
    std::printf("    %s\n    %s\n", gl.c_str(), gz.c_str());
    check(!pass && gl.find("ac gate dlss-edges: phase=A view=eye0 foreign_chroma=71.0 foreign_luma=0.0") == 0 &&
              gl.find("-> CHECK") != std::string::npos && zp && gz.find("PASS (the baseline") != std::string::npos,
          "the gate's line: the beige line a CHECK, the clean baseline phase G a PASS");
    // 0.9.16: a phase G reading foreign pixels is a broken measure, not a phase to rank; rates per million judged
    bool bp = true;
    const std::string gb = um_gate_line('G', "eye0", t, true, bp);
    std::printf("    %s\n", gb.substr(0, 260).c_str());
    check(
        gb.find("-> BROKEN MEASURE") != std::string::npos &&
            gb.find(printf_string("per million judged pixels: chroma %.1f", 71.0 * 1e6 / (w * h))) != std::string::npos,
        "control: phase G with foreign pixels -> BROKEN MEASURE; the figures per million judged pixels");
}

// 0.9.15, flips: a see-through fence (1-pixel beige wires over a dark background) that turns solid beige every 8th frame.
std::vector<float> fence(int w, int h, bool solid) {
    std::vector<float> px(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* q = &px[(static_cast<size_t>(y) * w + x) * 4];
            const bool wire = solid || x % 3 == 0 || y % 3 == 0;
            q[0] = wire ? 24.0f : 2.0f, q[1] = wire ? 20.0f : 2.5f, q[2] = wire ? 11.0f : 3.0f;
            q[3] = 1;
        }
    return px;
}
void flips() {
    const int w = 64, h = 48, tx = w / kUmFlipTile, ty = h / kUmFlipTile;
    UmGeometry g;
    g.w = g.inW = w;
    g.h = g.inH = h;
    const float level = 20.0f;
    const std::vector<float> see = fence(w, h, false), solid = fence(w, h, true);
    // (a) the input turns solid every 8th frame, the output as the input: counted in both.
    UmFrame fa, fb;
    {
        std::vector<std::vector<UmTile>> t;
        for (int f = 0; f < 17; ++f) {
            const std::vector<float>& px = f % 8 == 7 ? solid : see;
            t.push_back(um_tiles_ref(px, px, g, level, nullptr));
            if (t.size() >= 3) um_flips_ref(t[t.size() - 3], t[t.size() - 2], t[t.size() - 1], tx, ty, fa);
        }
    }
    // (b) the input steady, the output solid every 8th frame: the output's alone.
    {
        std::vector<std::vector<UmTile>> t;
        for (int f = 0; f < 17; ++f) {
            t.push_back(um_tiles_ref(f % 8 == 7 ? solid : see, see, g, level, nullptr));
            if (t.size() >= 3) um_flips_ref(t[t.size() - 3], t[t.size() - 2], t[t.size() - 1], tx, ty, fb);
        }
    }
    // (c) the control: a steady fence moving by more than the still limit: not judged.
    UmFrame fc;
    {
        std::vector<float> mv(static_cast<size_t>(w) * h * 2, 3.0f);
        std::vector<std::vector<UmTile>> t;
        for (int f = 0; f < 17; ++f) {
            const std::vector<float>& px = f % 8 == 7 ? solid : see;
            t.push_back(um_tiles_ref(px, px, g, level, &mv));
            if (t.size() >= 3) um_flips_ref(t[t.size() - 3], t[t.size() - 2], t[t.size() - 1], tx, ty, fc);
        }
    }
    const double n = fa.flips[1] ? fa.flips[1] : 1;
    char what[600];
    std::snprintf(what, sizeof(what),
                  "flips: (a) the input solid every 8th frame: input %u output %u of %u still tile-frames (two solid "
                  "frames x %d tiles); its states: around L %.3f C %.3f, flipped L %.3f C %.3f colour %.3f %.3f %.3f; "
                  "(b) the output alone: input %u output %u; (c) moving tiles: %u judged, %u flips",
                  fa.flips[0], fa.flips[1], fa.still, tx * ty, fa.state[1][0] / n, fa.state[1][2] / n,
                  fa.state[1][1] / n, fa.state[1][3] / n, fa.state[1][4] / n, fa.state[1][5] / n, fa.state[1][6] / n,
                  fb.flips[0], fb.flips[1], fc.still, fc.flips[0] + fc.flips[1]);
    check(fa.flips[0] == static_cast<uint32_t>(2 * tx * ty) && fa.flips[1] == fa.flips[0] && fb.flips[0] == 0 &&
              fb.flips[1] == static_cast<uint32_t>(2 * tx * ty) && fc.still == 0 && fc.flips[0] + fc.flips[1] == 0 &&
              fa.state[1][1] > fa.state[1][0] && fa.state[1][3] > fa.state[1][2],
          what);
    UmTally t;
    t.add(fb, 5);
    bool pass = true;
    const std::string line = um_flips_line('A', "eye0", t, pass);
    std::printf("    %s\n", line.c_str());
    check(!pass && line.find("ac gate dlss-flips: phase=A view=eye0 flips_in=0.00 flips_out=24.00") == 0 &&
              line.find("-> CHECK (the output's flips above 0.02% of the still tiles)") != std::string::npos,
          "the flips line: the output's flips a CHECK, the jitter's phase kept");
}

// 0.9.16: see-through tiles from the samples' depths, episodes, the marker's place.
void see_through_and_episodes() {
    char what[900];
    // a pixel's samples: a fence (wire 20 m, background 120 m, alternating) is mixed, a plain wall (20 m, a slope of 2%)
    // isn't; the mask's 0 left out. depth = a + b / distance (a 1, b -0.1: the near plane 0.1 m).
    const auto dev = [](double dist) { return static_cast<float>(1.0 - 0.1 / dist); };
    const float fenceS[4] = {dev(20), dev(120), dev(20), dev(120)},
                wall[4] = {dev(20), dev(20.2), dev(20.4), dev(20.1)}, masked[4] = {0, dev(20), 0, 0};
    const bool mf = um_mixed_ref(fenceS, 4, 1.0f, -0.1f), mw = um_mixed_ref(wall, 4, 1.0f, -0.1f),
               mm = um_mixed_ref(masked, 4, 1.0f, -0.1f);
    // a 64 x 48 view: the left half a fence (every pixel mixed), the right a wall; tiles of 16
    const int w = 64, h = 48, tx = w / kUmFlipTile, ty = h / kUmFlipTile;
    UmGeometry g;
    g.w = g.inW = w;
    g.h = g.inH = h;
    std::vector<uint8_t> mixed(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            mixed[static_cast<size_t>(y) * w + x] = um_mixed_ref(x < 32 ? fenceS : wall, 4, 1.0f, -0.1f);
    const std::vector<float> see = fence(w, h, false), solid = fence(w, h, true);
    const std::vector<UmTile> t0 = um_tiles_ref(see, see, g, 20.0f, nullptr, &mixed);
    int seeTiles = 0;
    for (const UmTile& t : t0) seeTiles += um_see_through(t.mixed) ? 1 : 0;
    std::snprintf(
        what, sizeof(what),
        "ac_dlss gate see-through: a fence's pixel mixed %d, a wall's %d, the mask's %d; see-through tiles %d "
        "of %d (the fence's half: %d) -> %s",
        mf, mw, mm, seeTiles, tx * ty, tx * ty / 2, mf && !mw && !mm && seeTiles == tx * ty / 2 ? "PASS" : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    check(!um_mixed_ref(wall, 4, 1.0f, -0.1f), "ac_dlss gate see-through control: a plain wall -> FAIL as it must");
    // episodes: 20 steady frames, 5 of the output (or the input and the output) solid, 10 steady again
    const auto run = [&](bool inputToo, UmFrame& f) {
        std::vector<UmEpiTile> st;
        for (int k = 0; k < 35; ++k) {
            const bool on = k >= 20 && k < 25;
            const std::vector<UmTile> t =
                um_tiles_ref(on ? solid : see, on && inputToo ? solid : see, g, 20.0f, nullptr, &mixed);
            um_episodes_ref(st, t, f);
        }
    };
    UmFrame outOnly, both;
    const auto lum = [](const double (&c)[3]) { return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]; };
    run(false, outOnly);
    run(true, both);
    const int all = tx * ty, half = all / 2;
    std::snprintf(
        what, sizeof(what),
        "ac_dlss gate episodes: the output solid 5 frames: output %u+%u (see-through+other; lengths 4-8: "
        "%u+%u) input %u+%u; the input solid too: output %u+%u input %u+%u; inside L %.3f outside L %.3f -> %s",
        outOnly.epi[1][1].n, outOnly.epi[1][0].n, outOnly.epi[1][1].hist[2], outOnly.epi[1][0].hist[2],
        outOnly.epi[0][1].n, outOnly.epi[0][0].n, both.epi[1][1].n, both.epi[1][0].n, both.epi[0][1].n,
        both.epi[0][0].n, outOnly.epi[1][1].n ? lum(outOnly.epi[1][1].inside) / outOnly.epi[1][1].n : 0.0,
        outOnly.epi[1][1].n ? lum(outOnly.epi[1][1].outside) / outOnly.epi[1][1].n : 0.0,
        outOnly.epi[1][1].n == static_cast<uint32_t>(half) && outOnly.epi[1][0].n == static_cast<uint32_t>(half) &&
                outOnly.epi[1][1].hist[2] == static_cast<uint32_t>(half) && outOnly.epi[0][1].n == 0 &&
                outOnly.epi[0][0].n == 0 && both.epi[1][1].n + both.epi[1][0].n == static_cast<uint32_t>(all) &&
                both.epi[0][1].n + both.epi[0][0].n == static_cast<uint32_t>(all)
            ? "PASS"
            : "CHECK");
    std::printf("    %s\n", what);
    check(std::string(what).find("-> PASS") != std::string::npos, what);
    // the tally's line: rates and the share away at once (the output solid: every see-through tile at once)
    UmTally tl;
    {
        std::vector<UmEpiTile> st;
        for (int k = 0; k < 35; ++k) {
            UmFrame f;
            const bool on = k >= 20 && k < 25;
            um_episodes_ref(st, um_tiles_ref(on ? solid : see, see, g, 20.0f, nullptr, &mixed), f);
            tl.add(f, 0, 1.0 / 90);
        }
    }
    bool ep = true;
    const std::string el = um_episodes_line('A', "eye0", tl, ep);
    std::printf("    %s\n", el.substr(0, 400).c_str());
    check(
        !ep && el.find("away at once largest 100.0%") != std::string::npos && el.find("-> CHECK") != std::string::npos,
        "the episodes line: the output's episodes on see-through tiles a CHECK, all of them away at once");
    // the marker: the 3rd phase of the list, eye 0 (left: its nasal side the right edge) and eye 1, 35% / 35%
    const UmMarker m0 = um_marker(0, 2000, 2000, 3, 35, 35), m1 = um_marker(1, 2000, 2000, 3, 35, 35);
    int squares0 = 0;
    for (int x = 0; x < 2000; ++x)
        if (um_marker_at(m0, x, static_cast<int>(m0.y0 + m0.size / 2)) == 2 &&
            um_marker_at(m0, x - 1, static_cast<int>(m0.y0 + m0.size / 2)) != 2)
            ++squares0;
    const float row = 3 * m0.size + 2 * m0.gap;
    std::snprintf(what, sizeof(what),
                  "the marker: size %.0f px gap %.0f rim %.0f; eye 0's row centred at %.0f,%.0f, eye 1's at %.0f,%.0f "
                  "(1300 / 700, 1300); %d squares across",
                  m0.size, m0.gap, m0.rim, m0.x0 + row / 2, m0.y0 + m0.size / 2, m1.x0 + row / 2, m1.y0 + m1.size / 2,
                  squares0);
    check(m0.size == 24 && std::fabs(m0.x0 + row / 2 - 1300) <= 1 && std::fabs(m1.x0 + row / 2 - 700) <= 1 &&
              std::fabs(m0.y0 + m0.size / 2 - 1300) <= 1 && squares0 == 3 &&
              um_marker(0, 100, 100, 0, 35, 35).count == 0,
          what);
}

int SIM_QVFR_TEST_MAIN() {
    flicker_keys();
    see_through_and_episodes();
    measure_ref();
    flips();
    scene_shift();
    mesh_bounds();
    focus_jitter();
    post_projection();
    focus_motion();
    sizes_and_rules();
    gates();
    hud_shaders();
    cars();
    cars_motion();
    return test_result();
}
