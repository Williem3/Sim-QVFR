// Offline check of [experiment] framegen_msaa_vectors (engine/multiview/logic_msaa_vectors.h, msaa_vectors_shader.h):
// the proof (last frame's inverse x this frame's previous = the identity whatever the car does, the jitter allowed);
// the camera's vectors land a point on its place in the frame before; with the car still they equal the paced warp's
// own head motion (layer/framegen_paced/warp.h), so the head's fill (cockpit, unproven frames) leaves pixels as drawn;
// and both GPU passes on WARP (the rows pass from a root CBV, the vectors pass) against the CPU maths: a proven frame,
// a frame missing, a wrong previous; control: the proof off hands the camera's vectors of a wrong frame.
// (recon: framegen/ace-msaa-vectors)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "engine/multiview/logic_msaa_vectors.h"
#include "engine/multiview/msaa_vectors_shader.h"
#include "layer/framegen_paced/warp.h"
#include "test_util.h"

namespace {

using namespace simqvfr::mv12;
namespace fw = simqvfr::layer::framegen_paced::warp;
using Microsoft::WRL::ComPtr;

constexpr float kNear = 0.1f;  // reversed infinite depth: depth = near / metres (terms 0, near)

struct D4 {
    double m[4][4] = {};
};
D4 mul(const D4& a, const D4& b) {
    D4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
D4 inverse(const D4& a) {
    double w[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) w[i][j] = j < 4 ? a.m[i][j] : (j - 4 == i ? 1 : 0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(w[r][c]) > std::fabs(w[p][c])) p = r;
        for (int j = 0; j < 8; ++j) std::swap(w[c][j], w[p][j]);
        const double d = w[c][c];
        for (int j = 0; j < 8; ++j) w[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = w[r][c];
                for (int j = 0; j < 8; ++j) w[r][j] -= f * w[c][j];
            }
    }
    D4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.m[i][j] = w[i][j + 4];
    return r;
}
Mat4 f4(const D4& a) {
    Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.r[i][j] = static_cast<float>(a.m[i][j]);
    return r;
}
fw::Pose pose(float yawDeg, float pitchDeg, float x, float y, float z) {
    const double a = yawDeg * 3.14159265358979 / 360, b = pitchDeg * 3.14159265358979 / 360;
    const double qy[4] = {0, std::sin(a), 0, std::cos(a)}, qx[4] = {std::sin(b), 0, 0, std::cos(b)};  // q = qy qx
    fw::Pose p;
    p.q[0] = static_cast<float>(qy[3] * qx[0] + qy[0] * qx[3] + qy[1] * qx[2] - qy[2] * qx[1]);
    p.q[1] = static_cast<float>(qy[3] * qx[1] - qy[0] * qx[2] + qy[1] * qx[3] + qy[2] * qx[0]);
    p.q[2] = static_cast<float>(qy[3] * qx[2] + qy[0] * qx[1] - qy[1] * qx[0] + qy[2] * qx[3]);
    p.q[3] = static_cast<float>(qy[3] * qx[3] - qy[0] * qx[0] - qy[1] * qx[1] - qy[2] * qx[2]);
    p.p[0] = x, p.p[1] = y, p.p[2] = z;
    return p;
}
// The camera's view-projection (row vectors: clip = (world, 1) x VP) from an eye's pose and tangents, reversed infinite
// depth, NDC y up; `jitterPx` moves the picture by that many eye pixels in x (clip x += j w).
D4 view_projection(const fw::Pose& p, const float (&t)[4], float w, double jitterPx = 0) {
    float m[9];
    fw::pose_matrix(p, m);  // (column vectors: world = m x eye + position)
    D4 c;
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) c.m[r][k] = m[k * 3 + r];
    c.m[3][0] = p.p[0], c.m[3][1] = p.p[1], c.m[3][2] = p.p[2], c.m[3][3] = 1;
    D4 pr;
    pr.m[0][0] = 2 / (t[1] - t[0]);
    pr.m[2][0] = (t[0] + t[1]) / (t[1] - t[0]);
    pr.m[1][1] = 2 / (t[2] - t[3]);
    pr.m[2][1] = (t[2] + t[3]) / (t[2] - t[3]);
    pr.m[2][3] = -1;
    pr.m[3][2] = kNear;
    D4 j;
    for (int i = 0; i < 4; ++i) j.m[i][i] = 1;
    j.m[3][0] = jitterPx * 2 / w;
    return mul(mul(inverse(c), pr), j);
}
// A world point's pixel (centre coordinates) in a w x h eye of `vp`.
bool pixel_of(const D4& vp, const double (&x)[3], double w, double h, double (&px)[2], double& depth) {
    double c[4] = {};
    for (int j = 0; j < 4; ++j) c[j] = x[0] * vp.m[0][j] + x[1] * vp.m[1][j] + x[2] * vp.m[2][j] + vp.m[3][j];
    if (c[3] <= 0) return false;
    px[0] = (c[0] / c[3] * 0.5 + 0.5) * w, px[1] = (0.5 - 0.5 * c[1] / c[3]) * h, depth = c[2] / c[3];
    return true;
}

void gate(const char* name, bool ok, const std::string& values) {
    char what[600];
    std::snprintf(what, sizeof(what), "msaa vectors gate %s: %s -> %s", name, values.c_str(), ok ? "PASS" : "CHECK");
    check(ok, what);
}
void control(const char* name, bool failed, const std::string& values) {
    char what[600];
    std::snprintf(what, sizeof(what), "msaa vectors gate %s control: %s -> %s", name, values.c_str(),
                  failed ? "FAIL as it must" : "CHECK");
    check(failed, what);
}
std::string num(double v) {
    char t[32];
    std::snprintf(t, sizeof(t), "%.3g", v);
    return t;
}

const float kTan[4] = {-1.0f, 0.9f, 0.85f, -1.0f};  // (an off-axis eye)
constexpr float kW = 64, kH = 48;

void proof() {
    const fw::Pose a = pose(0, 0, 0, 1.2f, 0), b = pose(2, 1, 0.05f, 1.2f, -0.4f);
    const D4 vpA = view_projection(a, kTan, kW), vpB = view_projection(b, kTan, kW);
    const float jitterNdc = 2 * 2 / kW;
    // Frame B: its previous = A's view-projection; the frame before's inverse = A's own inverse.
    float worst = 0;
    const bool ok = mvv_proven(f4(inverse(vpA)), f4(vpA), jitterNdc, 1e-3f, &worst);
    const bool jit1 = mvv_proven(f4(inverse(view_projection(a, kTan, kW, 1))), f4(vpA), jitterNdc, 1e-3f);
    gate("proof", ok && jit1 && worst < 1e-5f,
         "moved_car_identity=" + std::to_string(ok) + " worst_term=" + num(worst) +
             " jitter_1px_proven=" + std::to_string(jit1));
    // A frame missing: this frame's previous is B's, but the inverse kept is A's.
    float off = 0;
    const bool skipped = mvv_proven(f4(inverse(vpA)), f4(vpB), jitterNdc, 1e-3f, &off);
    const bool jit3 = mvv_proven(f4(inverse(view_projection(a, kTan, kW, 3))), f4(vpA), jitterNdc, 1e-3f);
    control("proof", !skipped && !jit3,
            "a_frame_missing_proven=" + std::to_string(skipped) + " (worst " + num(off) +
                ") jitter_3px_proven=" + std::to_string(jit3));
}

// A moving car: the camera's vector at a point's pixel lands on that point's pixel in the frame before.
void lands() {
    const fw::Pose was = pose(0, 0, 0, 1.2f, 0), now = pose(3, -1, 0.1f, 1.21f, -0.9f);
    const D4 vpW = view_projection(was, kTan, kW), vpN = view_projection(now, kTan, kW);
    const Mat4 inv = f4(inverse(vpN)), prev = f4(vpW);
    double worst = 0;
    int n = 0;
    for (double z = -3; z >= -60; z *= 1.7)
        for (double x = -0.5; x <= 0.5; x += 0.25) {
            const double p[3] = {x * -z * 0.6, 1.0 + 0.1 * x, z};
            double pn[2], pw[2], d, dw;
            if (!pixel_of(vpN, p, kW, kH, pn, d) || !pixel_of(vpW, p, kW, kH, pw, dw)) continue;
            float v[2], metres;
            if (!mvv_camera_vector(inv, prev, static_cast<float>(pn[0]), static_cast<float>(pn[1]), kW, kH,
                                   static_cast<float>(d), true, v, metres))
                continue;
            ++n;
            worst = std::max({worst, std::fabs(pn[0] + v[0] - pw[0]), std::fabs(pn[1] + v[1] - pw[1])});
        }
    gate("lands", n > 20 && worst < 2e-3, "points=" + std::to_string(n) + " worst_px=" + num(worst));
}

// The car still, the head moving: the camera's vectors are the head's own motion as the paced warp computes it, and the
// fill's twin is the warp's maths. Control: NDC y taken down.
void head_is_warps() {
    const fw::Pose was = pose(0, 0, 0.02f, 1.2f, 0.01f), now = pose(1.5f, 0.7f, 0.05f, 1.22f, -0.02f);
    const float tanWas[4] = {-1.0f, 0.9f, 0.85f, -1.0f}, tanNow[4] = {-0.98f, 0.92f, 0.86f, -0.99f};
    const D4 vpW = view_projection(was, tanWas, kW), vpN = view_projection(now, tanNow, kW);
    const Mat4 inv = f4(inverse(vpN)), prev = f4(vpW);
    const fw::Head h = fw::head_of(now, was);
    const MvvHead mh = mvv_head(now.q, now.p, was.q, was.p);
    double camOff = 0, twinOff = 0, flipped = 0;
    for (float y = 0.5f; y < kH; y += 5)
        for (float x = 0.5f; x < kW; x += 5)
            for (const float metres : {0.6f, 3.0f, 40.0f}) {
                const fw::Vec2 wv = fw::head_vector(h, tanNow, tanWas, kW, kH, x, y, metres);
                float v[2], m, t[2], vf[2];
                mvv_camera_vector(inv, prev, x, y, kW, kH, kNear / metres, true, v, m);
                mvv_head_vector(mh, tanNow, tanWas, kW, kH, x, y, metres, t);
                mvv_camera_vector(inv, prev, x, y, kW, kH, kNear / metres, false, vf, m);
                camOff = std::max({camOff, (double)std::fabs(v[0] - wv.x), (double)std::fabs(v[1] - wv.y)});
                twinOff = std::max({twinOff, (double)std::fabs(t[0] - wv.x), (double)std::fabs(t[1] - wv.y)});
                flipped = std::max({flipped, (double)std::fabs(vf[0] - wv.x), (double)std::fabs(vf[1] - wv.y)});
            }
    gate("head_is_warps", camOff < 2e-3 && twinOff < 1e-4,
         "camera_vs_warp_head_px=" + num(camOff) + " twin_vs_warp_px=" + num(twinOff));
    control("head_is_warps", flipped > 0.5, "NDC y down, off by " + num(flipped) + " px");
}

// The hand-over gate: 3 proofs of consecutive frames, the last recent. Control: a plain count of proofs (gaps ignored)
// would hand vectors after a skipped frame.
void gate_rung() {
    const auto run = [](std::initializer_list<std::pair<uint32_t, bool>> proofs, uint32_t now) {
        MvvGate g;
        int naive = 0;
        for (const auto& p : proofs) {
            mvv_gate_proof(g, p.first, p.second);
            naive = p.second ? naive + 1 : 0;
        }
        return std::make_pair(mvv_gate_allowed(g, 3, now), naive >= 3);
    };
    const bool three = run({{10, true}, {11, true}, {12, true}}, 13).first;
    const auto skipped = run({{10, true}, {11, true}, {13, true}}, 14);
    const bool failed = run({{10, true}, {11, false}, {12, true}, {13, true}}, 14).first;
    const bool old = run({{10, true}, {11, true}, {12, true}}, 30).first;
    MvvGate fresh;  // (the key going on, a new device: a fresh gate)
    const bool none = mvv_gate_allowed(fresh, 3, 1);
    gate("hand_over", three && !skipped.first && !failed && !old && !none,
         "three_in_a_row=" + std::to_string(three) + " a_frame_skipped=" + std::to_string(skipped.first) +
             " after_a_failure=" + std::to_string(failed) + " last_proof_old=" + std::to_string(old) +
             " fresh=" + std::to_string(none));
    control("hand_over", skipped.second, "a plain count hands after a skipped frame=" + std::to_string(skipped.second));
}

// A camera cut: a jump or a spin between frames is held back even when the previous block is consistent. Control:
// limits past any jump find none.
void cut_rung() {
    const fw::Pose a = pose(0, 0, 0, 1.2f, 0), drive = pose(2.5f, 0.5f, 0.05f, 1.2f, -0.6f),
                   jump = pose(0, 0, 50, 1.2f, -10), spin = pose(45, 0, 0, 1.2f, 0);
    const Mat4 ia = f4(inverse(view_projection(a, kTan, kW)));
    float moved = 0, deg = 0, jm = 0, jd = 0, sm = 0, sd = 0;
    const bool driving = mvv_cut(ia, f4(inverse(view_projection(drive, kTan, kW))), 3, 20, &moved, &deg);
    const bool jumped = mvv_cut(ia, f4(inverse(view_projection(jump, kTan, kW))), 3, 20, &jm, &jd);
    const bool spun = mvv_cut(ia, f4(inverse(view_projection(spin, kTan, kW))), 3, 20, &sm, &sd);
    gate("camera_cut", !driving && jumped && spun && std::fabs(moved - 0.602f) < 0.01f && std::fabs(sd - 45) < 0.5f,
         "driving_cut=" + std::to_string(driving) + " (moved " + num(moved) + " m, turned " + num(deg) +
             " deg) jump_50m_cut=" + std::to_string(jumped) + " (" + num(jm) +
             " m) spin_45deg_cut=" + std::to_string(spun) + " (" + num(sd) + " deg)");
    const bool loose = mvv_cut(ia, f4(inverse(view_projection(jump, kTan, kW))), 1e6f, 180);
    control("camera_cut", !loose, "limits past any jump: the 50 m jump cut=" + std::to_string(loose));
}

// Far from the world's origin (1, 5, 10 km) in fp32: the proof's worst term and the camera's vectors' error.
void far_rung() {
    std::string text, controlText;
    bool ok = true, caught = true;
    for (const float km : {1.0f, 5.0f, 10.0f}) {
        const float x = km * 1000;
        const fw::Pose was = pose(0, 0, x, 1.2f, x * 0.5f), now = pose(1.5f, 0.3f, x + 0.05f, 1.2f, x * 0.5f - 0.6f);
        const D4 vpW = view_projection(was, kTan, kW), vpN = view_projection(now, kTan, kW);
        float worst = 0;
        const bool proven = mvv_proven(f4(inverse(vpW)), f4(vpW), 2 * 2 / kW, 1e-3f, &worst);
        double off = 0;
        for (double z = -3; z >= -60; z *= 1.7)
            for (double dx = -0.4; dx <= 0.4; dx += 0.2) {
                // (a world point ahead of the now-camera: its own frame mapped to the world by inverting its view)
                const double ahead[3] = {dx * -z, 0.1, z};
                float m[9];
                fw::pose_matrix(now, m);
                const double p[3] = {now.p[0] + m[0] * ahead[0] + m[1] * ahead[1] + m[2] * ahead[2],
                                     now.p[1] + m[3] * ahead[0] + m[4] * ahead[1] + m[5] * ahead[2],
                                     now.p[2] + m[6] * ahead[0] + m[7] * ahead[1] + m[8] * ahead[2]};
                double pn[2], pw[2], d, dw;
                if (!pixel_of(vpN, p, kW, kH, pn, d) || !pixel_of(vpW, p, kW, kH, pw, dw)) continue;
                float v[2], metres;
                if (!mvv_camera_vector(f4(inverse(vpN)), f4(vpW), static_cast<float>(pn[0]), static_cast<float>(pn[1]),
                                       kW, kH, static_cast<float>(d), true, v, metres))
                    continue;
                // (in a 2000 px wide eye: the 64 px test eye's error times 2000 / 64)
                off = std::max(
                    {off, std::fabs(pn[0] + v[0] - pw[0]) * 2000 / kW, std::fabs(pn[1] + v[1] - pw[1]) * 2000 / kW});
            }
        ok = ok && proven && off < 0.5;
        text += " " + num(km) + "km: proven=" + std::to_string(proven) + " worst_term=" + num(worst) +
                " vector_error_px_at_2000=" + num(off);
        // (the control: a frame skipped at speed, 1 m a frame, and a 3 m jump: the rounding allowance mustn't pass them)
        const fw::Pose before = pose(0, 0, x, 1.2f, x * 0.5f + 1), jumpFrom = pose(0, 0, x, 1.2f, x * 0.5f + 3);
        const bool skipped = mvv_proven(f4(inverse(view_projection(before, kTan, kW))), f4(vpW), 2 * 2 / kW, 1e-3f);
        const bool jumped = mvv_proven(f4(inverse(view_projection(jumpFrom, kTan, kW))), f4(vpW), 2 * 2 / kW, 1e-3f);
        caught = caught && !skipped && !jumped;
        controlText += " " + num(km) + "km: skipped_frame_proven=" + std::to_string(skipped) +
                       " jump_3m_proven=" + std::to_string(jumped);
    }
    gate("far_from_origin", ok, text.substr(1));
    control("far_from_origin", caught, controlText.substr(1));
}

// Jittered matrices: the camera's vectors carry the jitter's change between frames; the pass takes it out (k3.zw:
// before - now). Control: without it they're off by that change.
void jitter_rung() {
    const fw::Pose was = pose(0, 0, 0, 1.2f, 0), now = pose(1, 0.2f, 0.03f, 1.2f, -0.4f);
    const double jb = 0.35, jn = -0.3;  // (render px, x)
    const Mat4 invJ = f4(inverse(view_projection(now, kTan, kW, jn))), prevJ = f4(view_projection(was, kTan, kW, jb));
    const Mat4 inv = f4(inverse(view_projection(now, kTan, kW))), prev = f4(view_projection(was, kTan, kW));
    double off = 0, raw = 0;
    for (float y = 0.5f; y < kH; y += 6)
        for (float x = 0.5f; x < kW; x += 6) {
            const float d = kNear / 10.0f;
            float vj[2], v[2], m;
            // (the jittered picture's pixel x shows the content of the plain picture's x - jn)
            mvv_camera_vector(invJ, prevJ, x, y, kW, kH, d, true, vj, m);
            mvv_camera_vector(inv, prev, x - static_cast<float>(jn), y, kW, kH, d, true, v, m);
            const float change[2] = {static_cast<float>(jb - jn), 0};
            off = std::max(
                {off, (double)std::fabs(vj[0] - change[0] - v[0]), (double)std::fabs(vj[1] - change[1] - v[1])});
            raw = std::max(raw, (double)std::fabs(vj[0] - v[0]));
        }
    gate("jitter", off < 2e-3, "the jitter's change taken out, off by " + num(off) + " px");
    control("jitter", raw > 0.5, "the change left in, off by " + num(raw) + " px");
}

// The jitter the matrices carry, read from them (an off-axis eye, near and 3 km from the origin), and the verdict:
// taken out only when it is the drawn change. ACE's own logged rows under MSAA (frame 2452, both eyes; 1444 x 1160 an
// eye) carry none. Control: the old rule, the drawn change taken out whenever it is known, is off by that change on
// matrices without jitter.
void jitter_carried_rung() {
    const float change[2] = {0.65f, 0};  // (jb - jn below, px)
    std::string text;
    bool ok = true;
    for (const float away : {0.0f, 3000.0f}) {
        const fw::Pose was = pose(0, 0, away, 1.2f, -away), now = pose(1, 0.2f, away + 0.03f, 1.2f, -away - 0.4f);
        float cj[2], cp[2];
        const bool rj = mvv_carried_px(f4(inverse(view_projection(now, kTan, kW, -0.3))),
                                       f4(view_projection(was, kTan, kW, 0.35)), kW, kH, true, cj);
        const bool rp = mvv_carried_px(f4(inverse(view_projection(now, kTan, kW))), f4(view_projection(was, kTan, kW)),
                                       kW, kH, true, cp);
        const uint32_t vj = mvv_jitter_verdict(rj, cj, true, change, kMvvJitterTolPx),
                       vp = mvv_jitter_verdict(rp, cp, true, change, kMvvJitterTolPx);
        ok = ok && rj && rp && std::fabs(cj[0] - change[0]) < 5e-3f && std::fabs(cj[1]) < 5e-3f &&
             std::fabs(cp[0]) < 5e-3f && std::fabs(cp[1]) < 5e-3f && vj == kMvvJitterTaken && vp == kMvvJitterNone;
        text += " at " + num(away) + " m: jittered carries " + num(cj[0]) + "," + num(cj[1]) + " px (verdict " +
                std::to_string(vj) + "), plain carries " + num(cp[0]) + "," + num(cp[1]) + " (verdict " +
                std::to_string(vp) + ")";
    }
    // ACE, frame 2452 (its msaa vectors log): rows 3-6 the inverse, 11-14 the previous, eye 0 then eye 1.
    const float aceInv[2][4][4] = {{{0.764023f, -0.0192199f, 0.958268f, -3.42939e-13f},
                                    {-0.00574287f, 0.984097f, 0.0243167f, 0},
                                    {3329.91f, 5815.75f, -5644.33f, 9.99999f},
                                    {0.655325f, 0.0270763f, -0.788386f, 6.66667e-06f}},
                                   {{0.764023f, -0.0192199f, 0.958268f, -3.42939e-13f},
                                    {-0.00574287f, 0.984097f, 0.0243167f, -2.67921e-15f},
                                    {3330.3f, 5815.74f, -5643.84f, 9.99999f},
                                    {0.912992f, 0.0205944f, -0.465211f, 6.66667e-06f}}};
    const float acePrev[2][4][4] = {{{0.640397f, -0.00592617f, -5.21293e-07f, 0.781938f},
                                     {-0.00942753f, 1.01551f, -1.33054e-08f, 0.0199582f},
                                     {0.532775f, 0.0250928f, 4.15358e-07f, -0.623036f},
                                     {92.9528f, -574.456f, 0.100416f, -623.648f}},
                                    {{0.376689f, -0.00592617f, -5.21293e-07f, 0.781938f},
                                     {-0.0161584f, 1.01551f, -1.33054e-08f, 0.0199582f},
                                     {0.742893f, 0.0250928f, 4.15358e-07f, -0.623036f},
                                     {303.226f, -574.456f, 0.100416f, -623.648f}}};
    float worstAce = 0;
    bool aceNone = true;
    for (int e = 0; e < 2; ++e) {
        Mat4 inv, prev;
        std::memcpy(inv.r, aceInv[e], sizeof(inv.r));
        std::memcpy(prev.r, acePrev[e], sizeof(prev.r));
        float c[2];
        const bool r = mvv_carried_px(inv, prev, 1444, 1160, true, c);
        aceNone = aceNone && r && mvv_jitter_verdict(r, c, true, change, kMvvJitterTolPx) == kMvvJitterNone;
        worstAce = std::max({worstAce, std::fabs(c[0]), std::fabs(c[1])});
    }
    gate("jitter_carried", ok && aceNone,
         text.substr(1) + "; ACE's rows carry at most " + num(worstAce) + " px (none: " + std::to_string(aceNone) +
             ")");
    // (the old rule on ACE's rows: the drawn change subtracted although they carry none)
    control("jitter_carried", std::fabs(change[0]) - worstAce > 0.5f,
            "the drawn change taken out whatever the matrices carry: ACE's vectors off by " +
                num(std::fabs(change[0]) - worstAce) + " px");
}

// Our fence's answers: a removed device (UINT64_MAX) never passes a proof's value; an old device's objects go once
// its fence passed their last list, or the device was removed. Control: the plain comparison reads a removed device's
// proofs as run.
void fence_rung() {
    const uint64_t gone = UINT64_MAX;
    const bool ok = mvv_fence_passed(5, 5) && !mvv_fence_passed(4, 5) && !mvv_fence_passed(gone, 5) &&
                    mvv_old_releasable(5, 5) && !mvv_old_releasable(4, 5) && mvv_old_releasable(gone, 5) &&
                    mvv_device_removed(gone) && !mvv_device_removed(0);
    gate("fence", ok,
         "proof_passed_at_removed=" + std::to_string(mvv_fence_passed(gone, 5)) +
             " old_objects_go_at_removed=" + std::to_string(mvv_old_releasable(gone, 5)) +
             " old_objects_go_in_flight=" + std::to_string(mvv_old_releasable(4, 5)));
    control("fence", gone >= 5, "the plain completed >= value reads a removed device's proof as run=" +
                                    std::to_string(gone >= 5));
}

// ---------------------------------------------------------------- the GPU passes on WARP

struct Gpu {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    ComPtr<ID3D12RootSignature> rowsRoot, vecRoot;
    ComPtr<ID3D12PipelineState> rowsPso, vecPso;
    ComPtr<ID3D12Resource> cb, rows, depth, depthUp, vec[2], dep[2], proof, back, proofBack;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT step = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint8_t* cbMapped = nullptr;
    void run() {
        l->Close();
        ID3D12CommandList* lists[] = {l.Get()};
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) Sleep(1);
        al->Reset();
        l->Reset(al.Get(), nullptr);
    }
};

ComPtr<ID3DBlob> compile(const char* src, size_t n, const char* name) {
    ComPtr<ID3DBlob> code, err;
    if (FAILED(D3DCompile(src, n, name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err))) {
        std::printf("%s: %s\n", name, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

bool gpu_setup(Gpu& g) {
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev))))
        return false;
    const ComPtr<ID3DBlob> rowsCs = compile(kMvvRowsCs, sizeof(kMvvRowsCs) - 1, "rows"),
                           vecCs = compile(kMvvVectorsCs, sizeof(kMvvVectorsCs) - 1, "vectors");
    if (!rowsCs || !vecCs) return false;
    ComPtr<ID3DBlob> blob, err;
    {  // (the core's root signatures, msaa_vectors.cpp mvv_setup)
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {1, 0, 4};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.rowsRoot));
    }
    {
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0},
            uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[5] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, kMvvConsts};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable = {1, &srv};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[3].DescriptorTable = {1, &uav};
        p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[4].Descriptor = {2, 0};
        const D3D12_ROOT_SIGNATURE_DESC rd{5, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        blob.Reset();
        D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.vecRoot));
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.rowsRoot.Get();
    pd.CS = {rowsCs->GetBufferPointer(), rowsCs->GetBufferSize()};
    if (FAILED(g.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.rowsPso)))) return false;
    pd.pRootSignature = g.vecRoot.Get();
    pd.CS = {vecCs->GetBufferPointer(), vecCs->GetBufferSize()};
    if (FAILED(g.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.vecPso)))) return false;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    const auto buffer = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 bytes, D3D12_RESOURCE_FLAGS fl,
                            D3D12_RESOURCE_STATES st, ComPtr<ID3D12Resource>& out) {
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  fl};
        return SUCCEEDED(
            g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&out)));
    };
    const D3D12_RESOURCE_FLAGS uavF = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!buffer(up, 8 * 512, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, g.cb) ||
        !buffer(def, kMvvRowsBytes, uavF, D3D12_RESOURCE_STATE_COMMON, g.rows) ||
        !buffer(def, kMvvProofPredicateAt + 16, uavF, D3D12_RESOURCE_STATE_COMMON, g.proof) ||
        !buffer(rb, kMvvProofPredicateAt + 16, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, g.proofBack) ||
        !buffer(rb, 2 * 16384, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, g.back))
        return false;
    g.cb->Map(0, nullptr, reinterpret_cast<void**>(&g.cbMapped));
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           static_cast<UINT64>(2 * kW),
                           static_cast<UINT>(kH),
                           1,
                           1,
                           DXGI_FORMAT_R32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                   IID_PPV_ARGS(&g.depth));
    UINT64 total = 0;
    g.dev->GetCopyableFootprints(&td, 0, 1, 0, &g.fp, nullptr, nullptr, &total);
    if (!buffer(up, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, g.depthUp)) return false;
    td.Width = static_cast<UINT64>(kW);
    td.Flags = uavF;
    for (int e = 0; e < 2; ++e) {
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                       IID_PPV_ARGS(&g.vec[e]));
        td.Format = DXGI_FORMAT_R32_FLOAT;
        g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                       IID_PPV_ARGS(&g.dep[e]));
    }
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap));
    g.step = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2DArray.MipLevels = 1;
    sv.Texture2DArray.ArraySize = 1;
    for (int e = 0; e < 2; ++e) {
        D3D12_CPU_DESCRIPTOR_HANDLE c = g.heap->GetCPUDescriptorHandleForHeapStart();
        c.ptr += static_cast<SIZE_T>(e) * 3 * g.step;
        g.dev->CreateShaderResourceView(g.depth.Get(), &sv, c);
        c.ptr += g.step;
        g.dev->CreateUnorderedAccessView(g.vec[e].Get(), nullptr, nullptr, c);
        c.ptr += g.step;
        g.dev->CreateUnorderedAccessView(g.dep[e].Get(), nullptr, nullptr, c);
    }
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q));
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.al));
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.al.Get(), nullptr, IID_PPV_ARGS(&g.l));
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    return g.q && g.l && g.fence;
}

// The scene's depth, both eyes side by side: a near block (0.6 m, the cockpit) left of x 16 in each eye, the rest at
// 4-40 m by row.
float metres_at(int x, int y) {
    return x % static_cast<int>(kW) < 16 ? 0.6f : 4.0f + 36.0f * static_cast<float>(y) / kH;
}

// The game's constant buffer for `eye` at slot `at` (512 bytes apart): viewport row 0, inverse 4-7, previous 8-11.
void game_rows(Gpu& g, int at, int eye, const D4& inv, const D4& prev) {
    float r[32][4] = {};
    r[0][0] = eye * kW, r[0][1] = 0, r[0][2] = kW, r[0][3] = kH;
    for (int k = 0; k < 4; ++k)
        for (int c = 0; c < 4; ++c) {
            r[4 + k][c] = static_cast<float>(inv.m[k][c]);
            r[8 + k][c] = static_cast<float>(prev.m[k][c]);
        }
    std::memcpy(g.cbMapped + at * 512, r, sizeof(r));
}
void rows_pass(Gpu& g, int at, uint32_t stamp) {
    const uint32_t packed = 0u | 4u << 8 | 8u << 16 | 1u << 24;
    const float half = kW * 0.5f;
    uint32_t k[4] = {stamp, packed, 32u, 0};
    std::memcpy(&k[3], &half, 4);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {g.rows.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    g.l->ResourceBarrier(1, &b);
    g.l->SetPipelineState(g.rowsPso.Get());
    g.l->SetComputeRootSignature(g.rowsRoot.Get());
    g.l->SetComputeRootConstantBufferView(0, g.cb->GetGPUVirtualAddress() + static_cast<UINT64>(at) * 512);
    g.l->SetComputeRoot32BitConstants(1, 4, k, 0);
    g.l->SetComputeRootUnorderedAccessView(2, g.rows->GetGPUVirtualAddress());
    g.l->Dispatch(1, 1, 1);
    b.Transition = {g.rows.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
    g.l->ResourceBarrier(1, &b);
    g.run();
}
float half_to_float(uint16_t bits) {
    const uint32_t s = bits >> 15, ex = (bits >> 10) & 31, mt = bits & 1023;
    const float f = ex ? std::ldexp(static_cast<float>(mt | 1024), static_cast<int>(ex) - 25)
                       : std::ldexp(static_cast<float>(mt), -24);
    return s ? -f : f;
}
struct Out {
    uint32_t proof[2][8] = {};  // (per eye: verdict, worst, stamps; the jitter's verdict, the change carried)
    uint64_t word[2] = {9, 9};  // (per eye: the object volumes' word, 0 proven, 1 not)
    std::vector<float> v[2];    // x, y per pixel
};
struct Ks {
    MvvConsts k[2];
};
Out vectors_pass(Gpu& g, const Ks& ks) {
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {g.rows.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    b[1].Transition = {g.proof.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    g.l->ResourceBarrier(2, b);
    ID3D12DescriptorHeap* heaps[] = {g.heap.Get()};
    g.l->SetDescriptorHeaps(1, heaps);
    g.l->SetPipelineState(g.vecPso.Get());
    g.l->SetComputeRootSignature(g.vecRoot.Get());
    g.l->SetComputeRootShaderResourceView(1, g.rows->GetGPUVirtualAddress());
    g.l->SetComputeRootUnorderedAccessView(4, g.proof->GetGPUVirtualAddress());
    for (int e = 0; e < 2; ++e) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = g.heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(e) * 3 * g.step;
        g.l->SetComputeRoot32BitConstants(0, kMvvConsts, &ks.k[e], 0);
        g.l->SetComputeRootDescriptorTable(2, h);
        h.ptr += g.step;
        g.l->SetComputeRootDescriptorTable(3, h);
        g.l->Dispatch((static_cast<UINT>(kW) + 7) / 8, (static_cast<UINT>(kH) + 7) / 8, 1);
    }
    D3D12_RESOURCE_BARRIER to[4] = {};
    to[0].Transition = {g.proof.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    to[1].Transition = {g.rows.Get(), 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
    to[2].Transition = {g.vec[0].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    to[3].Transition = {g.vec[1].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.l->ResourceBarrier(4, to);
    g.l->CopyBufferRegion(g.proofBack.Get(), 0, g.proof.Get(), 0, kMvvProofPredicateAt + 16);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT vf{};
    const D3D12_RESOURCE_DESC vd = g.vec[0]->GetDesc();
    g.dev->GetCopyableFootprints(&vd, 0, 1, 0, &vf, nullptr, nullptr, nullptr);
    for (int e = 0; e < 2; ++e) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT at = vf;
        at.Offset = static_cast<UINT64>(e) * 16384;
        const D3D12_TEXTURE_COPY_LOCATION dst{g.back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {at}};
        const D3D12_TEXTURE_COPY_LOCATION src{g.vec[e].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        g.l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER after[3] = {};
    after[0].Transition = {g.proof.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
    after[1].Transition = {g.vec[0].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    after[2].Transition = {g.vec[1].Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    g.l->ResourceBarrier(3, after);
    g.run();
    Out o;
    uint8_t* m = nullptr;
    g.proofBack->Map(0, nullptr, reinterpret_cast<void**>(&m));
    std::memcpy(o.proof, m, sizeof(o.proof));
    std::memcpy(o.word, m + kMvvProofPredicateAt, sizeof(o.word));
    g.proofBack->Unmap(0, nullptr);
    g.back->Map(0, nullptr, reinterpret_cast<void**>(&m));
    for (int e = 0; e < 2; ++e) {
        o.v[e].resize(static_cast<size_t>(kW * kH * 2));
        for (int y = 0; y < static_cast<int>(kH); ++y)
            for (int x = 0; x < static_cast<int>(kW); ++x) {
                const uint16_t* h =
                    reinterpret_cast<const uint16_t*>(m + e * 16384 + y * vf.Footprint.RowPitch) + x * 2;
                for (int c = 0; c < 2; ++c)
                    o.v[e][(static_cast<size_t>(y) * static_cast<size_t>(kW) + x) * 2 + c] = half_to_float(h[c]);
            }
    }
    g.back->Unmap(0, nullptr);
    return o;
}

void gpu() {
    Gpu g;
    if (!gpu_setup(g)) {
        check(false, "msaa vectors gate gpu: WARP or our passes not made -> CHECK");
        return;
    }
    {  // the depth
        uint8_t* m = nullptr;
        g.depthUp->Map(0, nullptr, reinterpret_cast<void**>(&m));
        for (int y = 0; y < static_cast<int>(kH); ++y)
            for (int x = 0; x < static_cast<int>(2 * kW); ++x) {
                const float d = kNear / metres_at(x, y);
                std::memcpy(m + y * g.fp.Footprint.RowPitch + x * 4, &d, 4);
            }
        g.depthUp->Unmap(0, nullptr);
        const D3D12_TEXTURE_COPY_LOCATION dst{g.depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{g.depthUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = g.fp;
        g.l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {g.depth.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        g.l->ResourceBarrier(1, &b);
        g.run();
    }
    // The car drives on and turns, the head moves in it: three frames' camera poses, and the head's own (the layer's).
    const fw::Pose head[3] = {pose(0, 0, 0, 1.2f, 0), pose(1, 0.5f, 0.01f, 1.2f, -0.01f),
                              pose(2.5f, 1, 0.02f, 1.21f, -0.01f)};
    const fw::Pose camPose[3] = {pose(0, 0, 0, 1.2f, 0), pose(2, 0.5f, 0.02f, 1.2f, -0.5f),
                                 pose(4.5f, 1, 0.05f, 1.21f, -1.1f)};
    D4 vp[3];
    for (int f = 0; f < 3; ++f) vp[f] = view_projection(camPose[f], kTan, kW);
    const float terms[2] = {0, kNear};
    const MvvHead h = mvv_head(head[2].q, head[2].p, head[1].q, head[1].p);
    const auto consts = [&](uint32_t now, bool proofOn) {
        Ks ks;
        for (int e = 0; e < 2; ++e)
            ks.k[e] = mvv_consts(now, static_cast<uint32_t>(e), proofOn, true, static_cast<uint32_t>(kW),
                                 static_cast<uint32_t>(kH), 1.5f, 2, 1e-3f, terms, kTan, kTan, h);
        return ks;
    };
    // The CPU's expectation: the camera's vector where proven and past the cockpit, else the head's own.
    std::string worstAt;
    const auto compare = [&](const Out& o, bool proven, int& camPx, int& headPx) {
        worstAt.clear();
        const Mat4 inv = f4(inverse(vp[2])), prev = f4(vp[1]);
        double worst = 0;
        camPx = headPx = 0;
        for (int e = 0; e < 2; ++e)
            for (int y = 0; y < static_cast<int>(kH); ++y)
                for (int x = 0; x < static_cast<int>(kW); ++x) {
                    const float px = x + 0.5f, py = y + 0.5f, metres = metres_at(x, y), d = kNear / metres;
                    float cv[2], hv[2], m;
                    const bool camOk = mvv_camera_vector(inv, prev, px, py, kW, kH, d, true, cv, m);
                    mvv_head_vector(h, kTan, kTan, kW, kH, px, py, metres, hv);
                    const bool useCam = proven && camOk && metres >= 1.5f;
                    (useCam ? camPx : headPx) += 1;
                    const float* want = useCam ? cv : hv;
                    const float* got = &o.v[e][(static_cast<size_t>(y) * static_cast<size_t>(kW) + x) * 2];
                    for (int c = 0; c < 2; ++c) {
                        const double off = std::fabs(got[c] - want[c]) / (0.05 + 0.002 * std::fabs(want[c]));
                        if (off > worst) {
                            worst = off;
                            char t[200];
                            std::snprintf(t, sizeof(t), " (worst: eye %d px %d,%d got %.3f,%.3f want %.3f,%.3f %s)", e,
                                          x, y, got[0], got[1], want[0], want[1], useCam ? "camera" : "head");
                            worstAt = t;
                        }
                    }
                }
        int zeros = 0, zx0 = 1 << 30, zx1 = -1, zy0 = 1 << 30, zy1 = -1;
        for (int e = 0; e < 2; ++e)
            for (int y = 0; y < static_cast<int>(kH); ++y)
                for (int x = 0; x < static_cast<int>(kW); ++x) {
                    const float* got = &o.v[e][(static_cast<size_t>(y) * static_cast<size_t>(kW) + x) * 2];
                    if (got[0] == 0 && got[1] == 0) {
                        ++zeros;
                        zx0 = std::min(zx0, x), zx1 = std::max(zx1, x), zy0 = std::min(zy0, y), zy1 = std::max(zy1, y);
                    }
                }
        char z[160];
        std::snprintf(z, sizeof(z), " zero_pixels=%d x %d-%d y %d-%d", zeros, zx0, zx1, zy0, zy1);
        worstAt += z;
        return worst;  // (1 or less: within RG16F's rounding)
    };
    int cam = 0, hd = 0;
    // 1. Proven: frame 1's rows (stamp 10), then frame 2's (11, its previous = frame 1's view-projection).
    for (int e = 0; e < 2; ++e) {
        game_rows(g, e, e, inverse(vp[1]), vp[0]);
        rows_pass(g, e, 10);
        game_rows(g, 2 + e, e, inverse(vp[2]), vp[1]);
        rows_pass(g, 2 + e, 11);
    }
    const Out ok = vectors_pass(g, consts(11, true));
    const double okOff = compare(ok, true, cam, hd);
    gate("gpu_proven",
         ok.proof[0][0] == 1 && ok.proof[1][0] == 1 && okOff <= 1 && cam > 0 && hd > 0 && ok.word[0] == 0 &&
             ok.word[1] == 0,
         "proof=" + std::to_string(ok.proof[0][0]) + "," + std::to_string(ok.proof[1][0]) + " volumes_word=" +
             std::to_string(ok.word[0]) + "," + std::to_string(ok.word[1]) +
             " by_camera_px=" + std::to_string(cam) + " cockpit_by_head_px=" + std::to_string(hd) +
             " off_in_rounding_units=" + num(okOff) + worstAt);
    // 2. A frame missing: only stamp 21's rows (the slot before holds stamp 10).
    for (int e = 0; e < 2; ++e) rows_pass(g, 2 + e, 21);
    const Out miss = vectors_pass(g, consts(21, true));
    const double missOff = compare(miss, false, cam, hd);
    gate("gpu_frame_missing", miss.proof[0][0] == 4 && miss.proof[1][0] == 4 && missOff <= 1 && cam == 0,
         "proof_bits=" + std::to_string(miss.proof[0][0]) + "," + std::to_string(miss.proof[1][0]) +
             " all_by_head=" + std::to_string(cam == 0) + " off=" + num(missOff) + worstAt);
    // 3. A wrong previous: the frame before's rows carry frame 0's inverse (frame 1 skipped).
    for (int e = 0; e < 2; ++e) {
        game_rows(g, e, e, inverse(vp[0]), vp[0]);
        rows_pass(g, e, 30);
        game_rows(g, 2 + e, e, inverse(vp[2]), vp[1]);
        rows_pass(g, 2 + e, 31);
    }
    const Out wrong = vectors_pass(g, consts(31, true));
    const double wrongOff = compare(wrong, false, cam, hd);
    gate("gpu_wrong_previous", wrong.proof[0][0] == 8 && wrong.proof[1][0] == 8 && wrongOff <= 1 && cam == 0,
         "proof_bits=" + std::to_string(wrong.proof[0][0]) + "," + std::to_string(wrong.proof[1][0]) +
             " all_by_head=" + std::to_string(cam == 0) + " off=" + num(wrongOff));
    // 4. A camera cut: frame 1's camera 50 m away, its previous block consistent (the proof alone would pass).
    const D4 jumped = view_projection(pose(0, 0, 50, 1.2f, -10), kTan, kW);
    for (int e = 0; e < 2; ++e) {
        game_rows(g, e, e, inverse(vp[1]), vp[0]);
        rows_pass(g, e, 40);
        game_rows(g, 2 + e, e, inverse(jumped), vp[1]);
        rows_pass(g, 2 + e, 41);
    }
    const Out cutOut = vectors_pass(g, consts(41, true));
    const double cutOff = compare(cutOut, false, cam, hd);
    gate("gpu_camera_cut",
         cutOut.proof[0][0] == 16 && cutOut.proof[1][0] == 16 && cutOff <= 1 && cam == 0 && cutOut.word[0] == 1 &&
             cutOut.word[1] == 1,
         "proof_bits=" + std::to_string(cutOut.proof[0][0]) + "," + std::to_string(cutOut.proof[1][0]) +
             " all_by_head=" + std::to_string(cam == 0) + " off=" + num(cutOff) +
             " volumes_word=" + std::to_string(cutOut.word[0]) + "," + std::to_string(cutOut.word[1]));
    // Control: the proof off: the camera's vectors handed for a frame whose rows don't prove.
    for (int e = 0; e < 2; ++e) {
        game_rows(g, e, e, inverse(vp[0]), vp[0]);
        rows_pass(g, e, 30);
        game_rows(g, 2 + e, e, inverse(vp[2]), vp[1]);
        rows_pass(g, 2 + e, 31);
    }
    const Out off = vectors_pass(g, consts(31, false));
    const double offOff = compare(off, false, cam, hd);
    control("gpu_wrong_previous", offOff > 1, "the proof off: off the head's fill by " + num(offOff) + " units");
    // 5. The jitter, read from the matrices on the GPU: frame 1 and 2 jittered (0.35 then -0.3 px) with the drawn
    // change known: taken out (the vectors are the plain camera's at the content's pixel, as the CPU has them); plain
    // matrices with the same drawn change: nothing carried, nothing taken out. Control: the old rule (flag 8: the
    // drawn change taken out whatever the matrices carry) is off by the change on the plain ones.
    const float change[2] = {0.65f, 0};
    const auto jitterKs = [&](uint32_t now, bool always) {
        Ks ks = consts(now, true);
        for (int e = 0; e < 2; ++e) {
            mvv_cut_limits(ks.k[e], 3, 20, change, true);
            if (always) ks.k[e].k0[3] |= kMvvJitterAlwaysForTests;
        }
        return ks;
    };
    const auto camOff = [&](const Out& o, const D4& inv, const D4& prev, float sub) {
        double worst = 0;
        for (int e = 0; e < 2; ++e)
            for (int y = 0; y < static_cast<int>(kH); ++y)
                for (int x = 16; x < static_cast<int>(kW); ++x) {  // (past the cockpit block: the camera's)
                    float cv[2], m;
                    const float px = x + 0.5f, py = y + 0.5f;
                    mvv_camera_vector(f4(inv), f4(prev), px, py, kW, kH, kNear / metres_at(x, y), true, cv, m);
                    const float* got = &o.v[e][(static_cast<size_t>(y) * static_cast<size_t>(kW) + x) * 2];
                    worst = std::max({worst, std::fabs(got[0] - (cv[0] - sub)) / (0.05 + 0.002 * std::fabs(cv[0])),
                                      std::fabs(got[1] - cv[1]) / (0.05 + 0.002 * std::fabs(cv[1]))});
                }
        return worst;
    };
    const D4 vpJ1 = view_projection(camPose[1], kTan, kW, 0.35), vpJ2 = view_projection(camPose[2], kTan, kW, -0.3);
    for (int e = 0; e < 2; ++e) {
        game_rows(g, e, e, inverse(vpJ1), vp[0]);
        rows_pass(g, e, 50);
        game_rows(g, 2 + e, e, inverse(vpJ2), vpJ1);
        rows_pass(g, 2 + e, 51);
    }
    const Out jit = vectors_pass(g, jitterKs(51, false));
    const double jitOff = camOff(jit, inverse(vpJ2), vpJ1, change[0]);
    float carried[2];
    std::memcpy(carried, &jit.proof[0][5], 8);
    gate("gpu_jitter_taken", jit.proof[0][0] == 1 && jit.proof[0][4] == kMvvJitterTaken &&
                                 jit.proof[1][4] == kMvvJitterTaken && jitOff <= 1,
         "proof=" + std::to_string(jit.proof[0][0]) + " jitter_verdict=" + std::to_string(jit.proof[0][4]) + "," +
             std::to_string(jit.proof[1][4]) + " carried_px=" + num(carried[0]) + "," + num(carried[1]) +
             " off_in_rounding_units=" + num(jitOff));
    for (int e = 0; e < 2; ++e) {
        game_rows(g, e, e, inverse(vp[1]), vp[0]);
        rows_pass(g, e, 60);
        game_rows(g, 2 + e, e, inverse(vp[2]), vp[1]);
        rows_pass(g, 2 + e, 61);
    }
    const Out plain = vectors_pass(g, jitterKs(61, false));
    const double plainOff = camOff(plain, inverse(vp[2]), vp[1], 0);
    gate("gpu_jitter_none", plain.proof[0][4] == kMvvJitterNone && plain.proof[1][4] == kMvvJitterNone && plainOff <= 1,
         "jitter_verdict=" + std::to_string(plain.proof[0][4]) + "," + std::to_string(plain.proof[1][4]) +
             " (the drawn change 0.65 px known) off_in_rounding_units=" + num(plainOff));
    const Out always = vectors_pass(g, jitterKs(61, true));
    const double alwaysOff = camOff(always, inverse(vp[2]), vp[1], 0);
    control("gpu_jitter_none", alwaysOff > 1,
            "the drawn change taken out whatever the matrices carry: off by " + num(alwaysOff) + " units");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    proof();
    gate_rung();
    cut_rung();
    far_rung();
    jitter_rung();
    jitter_carried_rung();
    fence_rung();
    lands();
    head_is_warps();
    gpu();
    return test_result();
}
