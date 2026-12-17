// Assetto Corsa's mod 0.9.11, the upscaler's pure parts (src/games/ac/mod_upscale_logic.h), the UI mask's HUD shaders
// (mod_fgen_logic.h FgenUiShaders) and the cars census (mod_cars_logic.h), each check with a control that must fail:
//  - the focus view's jitter: a known jitter sequence (Halton, eight phases) through each eye's projection and the twins'
//    remap shifted by up_focus_remap: every view's drawn offset (simulated through the clip maths, both eyes with their
//    own remaps, both focus views) equals the jitter handed to the service, in sign and size; the unshifted remap
//    (control) gives the eye's jitter times the focus density instead;
//  - the vectors' postProjection: the eye's jitter taken out of a jittered projection, and a focus view's remap after
//    it plus the service's own clip shift, reproduce the clip as drawn;
//  - render sizes (even, at most the output, scale 1 the output), the reset rule, the switch rule;
//  - the gates' logic with their controls (dlss-inputs and its flipped sign, dlss-steady and its negated jitter);
//  - two HUD shaders alternating: both found every frame;
//  - the cars census: two cars of one model sharing vertex buffers (ambiguous), parts drawn in another order the next
//    frame (the mesh follows them, the order doesn't), the player's car told from another by distance and speed.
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

int SIM_QVFR_TEST_MAIN() {
    scene_shift();
    mesh_bounds();
    focus_jitter();
    post_projection();
    sizes_and_rules();
    gates();
    hud_shaders();
    cars();
    cars_motion();
    return test_result();
}
