// [experiment] framegen_msaa_vectors: the rules of frame generation's vectors under the game's MSAA that need no device
// (tests/msaa_vectors_test.cpp), the same maths as the GPU pass in msaa_vectors.cpp (kMvvCs). The game's own MSAA resolve
// reprojects its history by the camera alone, from its constants: a row-vector inverse view-projection of this frame
// (world = (ndc, depth, 1) x inverse, divided by w; 1 / w is the distance along the view) and the view-projection of the
// frame before (clip before = (world, 1) x previous). Our vectors are made the same way. (recon: framegen/ace-msaa-vectors)
//   the proof: last frame's inverse x this frame's previous is the identity (whatever the car does), within a limit:
//     "previous" really is the frame before and no frame was skipped. Not met, a frame missing: unknown.
//   unknown, and the cockpit (nearer than a set distance, it moves with the head): the head's own motion only, which
//     the paced warp takes out again (the vectors hold the head's motion): those pixels stay as drawn.
// The head's own motion (mvv_head, mvv_head_vector; the vectors pass's head part) follows the paced warp's head_of and
// head_vector (layer/framegen_paced/warp.h, warp_shader.h), ported from AMS2 QVFR. PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <cmath>
#include <cstdint>

namespace simqvfr::mv12 {

struct Mat4 {
    float r[4][4] = {};  // rows; a point is a row vector
};
inline Mat4 mat_mul(const Mat4& a, const Mat4& b) {
    Mat4 m;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.r[i][k] * b.r[k][j];
            m.r[i][j] = s;
        }
    return m;
}
inline void row_times(const float (&v)[4], const Mat4& m, float (&out)[4]) {
    for (int j = 0; j < 4; ++j) out[j] = v[0] * m.r[0][j] + v[1] * m.r[1][j] + v[2] * m.r[2][j] + v[3] * m.r[3][j];
}

// The proof: `lastInverse` x `previous` against the identity. The clip x and y of the translation row may be off by
// the jitter (up to a pixel of the eye: `xyLimit` in NDC); every other term within `limit` plus fp32's rounding of
// its own sum (kMvvRounding x the sum of its products' sizes): far from the world's origin the depth row cancels
// terms of 1e4 and more (ACE: 12500 at 0.9 km), whose rounding alone passes a fixed limit. Not finite: not proven.
inline constexpr float kMvvRounding = 8.0f / 16777216.0f;  // 8 x 2^-24
inline bool mvv_proven(const Mat4& lastInverse, const Mat4& previous, float xyLimit, float limit,
                       float* worst = nullptr) {
    const Mat4 m = mat_mul(lastInverse, previous);
    float far_ = 0;
    bool ok = true;
    // (homogeneous: the product may be the identity up to a scale; normalise by its [3][3])
    const float s = m.r[3][3];
    if (!std::isfinite(s) || std::fabs(s) < 1e-12f) return false;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            const float v = m.r[i][j] / s, want = i == j ? 1.0f : 0.0f;
            if (!std::isfinite(v)) return false;
            const float off = std::fabs(v - want);
            float size = 0;
            for (int k = 0; k < 4; ++k) size += std::fabs(lastInverse.r[i][k] * previous.r[k][j]);
            const float rounding = kMvvRounding * size / std::fabs(s);
            const bool jitterTerm = i == 3 && j < 2;  // (the translation row's clip x and y)
            ok &= off <= (jitterTerm ? xyLimit : limit) + rounding;
            if (!jitterTerm) far_ = std::fmax(far_, off);
        }
    if (worst) *worst = far_;
    return ok;
}

// The eye's own move between two frames, as the paced warp has it (layer/framegen_paced/warp.h head_of): rows of the
// turn from now's frame into before's, now's place in before's frame (metres). Poses: orientation x, y, z, w, position.
struct MvvHead {
    float turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    float move[3] = {};
};
inline void mvv_rotation(const float (&q)[4], float (&m)[9]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - z * w), m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w), m[4] = 1 - 2 * (x * x + z * z), m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w), m[7] = 2 * (y * z + x * w), m[8] = 1 - 2 * (x * x + y * y);
}
inline MvvHead mvv_head(const float (&nowQ)[4], const float (&nowP)[3], const float (&wasQ)[4],
                        const float (&wasP)[3]) {
    float n[9], b[9];
    mvv_rotation(nowQ, n);
    mvv_rotation(wasQ, b);
    MvvHead h;
    const float d[3] = {nowP[0] - wasP[0], nowP[1] - wasP[1], nowP[2] - wasP[2]};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) h.turn[r * 3 + c] = b[r] * n[c] + b[3 + r] * n[3 + c] + b[6 + r] * n[6 + c];
        h.move[r] = b[r] * d[0] + b[3 + r] * d[1] + b[6 + r] * d[2];
    }
    return h;
}

// The vector a still point at eye pixel (x, y), `metres` along the view, has from the head alone (render px towards the
// frame before): the paced warp's head_vector. tan: left, right, up, down; now and before.
inline void mvv_head_vector(const MvvHead& h, const float (&tan)[4], const float (&was)[4], float w, float hgt, float x,
                            float y, float metres, float (&v)[2]) {
    const float d[3] = {tan[0] + x / w * (tan[1] - tan[0]), tan[2] - y / hgt * (tan[2] - tan[3]), -1};
    float r[3];
    for (int i = 0; i < 3; ++i) {
        r[i] = h.turn[i * 3] * d[0] + h.turn[i * 3 + 1] * d[1] + h.turn[i * 3 + 2] * d[2];
        if (metres < 1e29f) r[i] += h.move[i] / metres;
    }
    if (r[2] > -1e-6f) {
        v[0] = v[1] = 0;
        return;
    }
    v[0] = (r[0] / -r[2] - was[0]) / (was[1] - was[0]) * w - x;
    v[1] = (was[2] - r[1] / -r[2]) / (was[2] - was[3]) * hgt - y;
}

// A pixel's vector by the camera (render px towards the frame before) and its distance: pixel centre (x, y) of a w x h
// eye, the device depth there, ndc y up when `yUp`. False: not reprojectable (behind, at infinity): the distance 1e30.
inline bool mvv_camera_vector(const Mat4& inverse, const Mat4& previous, float x, float y, float w, float h,
                              float depth, bool yUp, float (&v)[2], float& metres) {
    const float u = x / w, t = y / h;
    const float ndc[4] = {2 * u - 1, yUp ? 1 - 2 * t : 2 * t - 1, depth, 1};
    float wh[4], clip[4];
    row_times(ndc, inverse, wh);
    if (!std::isfinite(wh[3]) || wh[3] <= 1e-12f) {
        metres = 1e30f;
        v[0] = v[1] = 0;
        return false;
    }
    metres = 1.0f / wh[3];
    const float world[4] = {wh[0] / wh[3], wh[1] / wh[3], wh[2] / wh[3], 1};
    row_times(world, previous, clip);
    if (!std::isfinite(clip[3]) || clip[3] <= 1e-12f) {
        v[0] = v[1] = 0;
        return false;
    }
    const float px = (clip[0] / clip[3] * 0.5f + 0.5f) * w;
    const float ny = clip[1] / clip[3];
    const float py = (yUp ? 0.5f - 0.5f * ny : 0.5f * ny + 0.5f) * h;
    v[0] = px - x, v[1] = py - y;
    return true;
}

// The hand-over gate: vectors handed only after `need` proofs in a row, of consecutive frames, the last of them recent
// (within kMvvGateLag frames of now). A failed proof, a skipped frame (no proof for it) or the key going on (reset)
// starts it afresh.
inline constexpr uint32_t kMvvGateLag = 8;
struct MvvGate {
    uint32_t streak = 0, lastStamp = 0;
    bool lastProven = false;
};
inline void mvv_gate_proof(MvvGate& g, uint32_t stamp, bool proven) {
    if (!proven) {
        g.streak = 0, g.lastProven = false;
    } else {
        if (g.lastStamp && stamp != g.lastStamp + 1) g.streak = 0;  // (a frame between without a proof)
        ++g.streak, g.lastProven = true;
    }
    g.lastStamp = stamp;
}
inline bool mvv_gate_allowed(const MvvGate& g, uint32_t need, uint32_t now) {
    return g.lastProven && g.streak >= need && g.lastStamp && now - g.lastStamp <= kMvvGateLag;
}
inline const char* mvv_gate_why(const MvvGate& g, uint32_t need, uint32_t now) {
    if (!g.lastStamp) return "no proof read back yet (since the key went on or a new device)";
    if (!g.lastProven) return "the last proof read back failed";
    if (g.streak < need) return "fewer proofs in a row than asked (since a failure or a skipped frame)";
    if (now - g.lastStamp > kMvvGateLag) return "the last proof read back is too old";
    return "allowed";
}

// The jitter the resolve's matrices carry, read from the matrices themselves (each frame, on the GPU: the vectors
// pass's vp_shift / inverse_shift). A view-projection whose projection is shifted in NDC by o (its off-centre plus any
// jitter) has its x and y columns' rotation parts off the w column's by o: o = (x . w, y . w) / (w . w) over the upper
// three rows (the camera's axes are orthogonal). An inverse block has its translation row moved by -o along its x and y
// rows once the camera place (the depth row, scaled by the rows' w) is taken out. The camera's vectors then carry
// 0.5 w (o_prev - o_now) px of it (y by the NDC's direction): taken out only when that is the drawn jitter's change
// (`drawn`, before - now, render px) within kMvvJitterTolPx; nothing carried leaves the vectors as they are.
inline constexpr float kMvvJitterTolPx = 0.05f;
inline constexpr uint32_t kMvvJitterTaken = 1, kMvvJitterNone = 2, kMvvJitterDiffers = 3, kMvvJitterUnread = 4;
inline bool mvv_vp_shift(const Mat4& vp, float (&o)[2]) {
    float xw = 0, yw = 0, ww = 0;
    for (int r = 0; r < 3; ++r)
        xw += vp.r[r][0] * vp.r[r][3], yw += vp.r[r][1] * vp.r[r][3], ww += vp.r[r][3] * vp.r[r][3];
    if (!(ww > 1e-20f)) return false;
    o[0] = xw / ww, o[1] = yw / ww;
    return std::isfinite(o[0]) && std::isfinite(o[1]);
}
inline bool mvv_inverse_shift(const Mat4& inv, float (&o)[2]) {
    if (!(std::fabs(inv.r[2][3]) > 1e-20f)) return false;
    const float k = inv.r[3][3] / inv.r[2][3];
    float d[3], a = 0, b = 0, da = 0, db = 0;
    for (int j = 0; j < 3; ++j) {
        d[j] = inv.r[3][j] - k * inv.r[2][j];
        a += inv.r[0][j] * inv.r[0][j], b += inv.r[1][j] * inv.r[1][j];
        da += d[j] * inv.r[0][j], db += d[j] * inv.r[1][j];
    }
    if (!(a > 1e-20f) || !(b > 1e-20f)) return false;
    o[0] = -da / a, o[1] = -db / b;
    return std::isfinite(o[0]) && std::isfinite(o[1]);
}
// The jitter's change the camera's vectors carry from `inverse` (this frame's) and `previous` (render px, before - now).
inline bool mvv_carried_px(const Mat4& inverse, const Mat4& previous, float w, float h, bool yUp, float (&px)[2]) {
    float on[2], ob[2];
    if (!mvv_inverse_shift(inverse, on) || !mvv_vp_shift(previous, ob)) return false;
    px[0] = 0.5f * w * (ob[0] - on[0]), px[1] = (yUp ? -0.5f : 0.5f) * h * (ob[1] - on[1]);
    return true;
}
inline uint32_t mvv_jitter_verdict(bool carriedKnown, const float (&carried)[2], bool drawnKnown,
                                   const float (&drawn)[2], float tol) {
    if (!carriedKnown) return kMvvJitterUnread;
    const bool drawnMoves = std::fmax(std::fabs(drawn[0]), std::fabs(drawn[1])) > tol;
    if (drawnKnown && drawnMoves && std::fabs(carried[0] - drawn[0]) <= tol && std::fabs(carried[1] - drawn[1]) <= tol)
        return kMvvJitterTaken;
    if (std::fmax(std::fabs(carried[0]), std::fabs(carried[1])) <= tol) return kMvvJitterNone;
    return kMvvJitterDiffers;
}
inline const char* mvv_jitter_name(uint32_t v) {
    switch (v) {
        case kMvvJitterTaken:
            return "the matrices carry the drawn jitter's change: taken out";
        case kMvvJitterNone:
            return "the matrices carry no jitter: nothing taken out";
        case kMvvJitterDiffers:
            return "the matrices carry a shift that isn't the drawn jitter's change (or the drawn isn't known): kept";
        case kMvvJitterUnread:
            return "the matrices' shift can't be read: nothing taken out";
    }
    return "?";
}

// Our fence's completed value: UINT64_MAX is a removed device's answer, never a list that ran (nothing read back
// from it is true). An old device's objects may go once its fence passed their last list, or the device was removed.
inline bool mvv_device_removed(uint64_t completed) {
    return completed == UINT64_MAX;
}
inline bool mvv_fence_passed(uint64_t completed, uint64_t value) {
    return !mvv_device_removed(completed) && completed >= value;
}
inline bool mvv_old_releasable(uint64_t completed, uint64_t lastValue) {
    return mvv_device_removed(completed) || completed >= lastValue;
}

// The vectors pass's b0 (msaa_vectors_shader.h kMvvVectorsCs), as the core and the tests fill it.
struct MvvConsts {
    uint32_t k0[4] = {};  // stamp now, stamp before, eye, flags (1 the proof on, 2 depth terms known, 4 drawn jitter)
    float k1[4] = {};     // w, h, cockpit metres, the jitter terms' limit (NDC)
    float k2[4] = {};     // the other terms' limit, t0, t1, the jitter's tolerance (px)
    float tanNow[4] = {}, tanWas[4] = {};
    float hm[3][4] = {};  // the head's turn rows, w: its move
    float k3[4] = {};     // the cut's metres and cosine; the drawn jitter's change (before - now, render px)
};
static_assert(sizeof(MvvConsts) == 36 * 4, "b0 is 36 dwords");
// (kMvvJitterAlwaysForTests: the tests' control, the drawn change taken out whatever the matrices carry)
inline constexpr uint32_t kMvvProofOn = 1, kMvvTermsKnown = 2, kMvvDrawnKnown = 4, kMvvJitterAlwaysForTests = 8;
// The jitter terms may be off by `jitterPx` eye pixels (2 px / eye width in NDC each).
inline MvvConsts mvv_consts(uint32_t stampNow, uint32_t eye, bool proofOn, bool termsKnown, uint32_t w, uint32_t h,
                            float cockpitMetres, float jitterPx, float limit, const float (&terms)[2],
                            const float (&tanNow)[4], const float (&tanWas)[4], const MvvHead& head) {
    MvvConsts k;
    k.k0[0] = stampNow, k.k0[1] = stampNow - 1, k.k0[2] = eye;
    k.k0[3] = (proofOn ? kMvvProofOn : 0) | (termsKnown ? kMvvTermsKnown : 0);
    k.k1[0] = static_cast<float>(w), k.k1[1] = static_cast<float>(h), k.k1[2] = cockpitMetres;
    k.k1[3] = w ? 2 * jitterPx / static_cast<float>(w) : 0;
    k.k2[0] = limit, k.k2[1] = terms[0], k.k2[2] = terms[1], k.k2[3] = kMvvJitterTolPx;
    for (int i = 0; i < 4; ++i) k.tanNow[i] = tanNow[i], k.tanWas[i] = tanWas[i];
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) k.hm[r][c] = head.turn[r * 3 + c];
        k.hm[r][3] = head.move[r];
    }
    k.k3[0] = 3, k.k3[1] = 0.9396926f;  // (the defaults: 3 m and 20 degrees a frame; mvv_cut_limits sets them)
    return k;
}
// `drawnKnown`: the drawn jitter's change is known (else 0, 0 and the matrices' shift is only reported).
inline void mvv_cut_limits(MvvConsts& k, float metres, float degrees, const float (&jitterChange)[2],
                           bool drawnKnown = true) {
    k.k3[0] = metres, k.k3[1] = std::cos(degrees * 3.14159265f / 180);
    k.k3[2] = jitterChange[0], k.k3[3] = jitterChange[1];
    k.k0[3] = drawnKnown ? k.k0[3] | kMvvDrawnKnown : k.k0[3] & ~kMvvDrawnKnown;
}
// A camera's place and its forward and up axes (unit) from its inverse view-projection: the place is the row of the
// depth (clip (0, 0, c, 0) is the view's origin), the axes towards NDC (0, 0, 0.5) and (0, 1, 0.5).
inline void mvv_camera_of(const Mat4& inv, float (&place)[3], float (&fwd)[3], float (&up)[3]) {
    float f[4], u[4];
    for (int j = 0; j < 4; ++j) {
        f[j] = 0.5f * inv.r[2][j] + inv.r[3][j];
        u[j] = inv.r[1][j] + 0.5f * inv.r[2][j] + inv.r[3][j];
    }
    float nf = 0, nu = 0;
    for (int j = 0; j < 3; ++j) {
        place[j] = inv.r[2][j] / inv.r[2][3];
        fwd[j] = f[j] / f[3] - place[j], up[j] = u[j] / u[3] - place[j];
        nf += fwd[j] * fwd[j], nu += up[j] * up[j];
    }
    for (int j = 0; j < 3; ++j) fwd[j] /= std::sqrt(nf), up[j] /= std::sqrt(nu);
}
// A camera cut between last frame and this one: moved past `metres` or turned past `degrees` (either axis).
inline bool mvv_cut(const Mat4& lastInverse, const Mat4& inverse, float metres, float degrees, float* moved = nullptr,
                    float* turnedDeg = nullptr) {
    float pn[3], fn[3], un[3], pb[3], fb[3], ub[3];
    mvv_camera_of(inverse, pn, fn, un);
    mvv_camera_of(lastInverse, pb, fb, ub);
    const float d = std::sqrt((pn[0] - pb[0]) * (pn[0] - pb[0]) + (pn[1] - pb[1]) * (pn[1] - pb[1]) +
                              (pn[2] - pb[2]) * (pn[2] - pb[2]));
    const float c =
        std::fmin(fn[0] * fb[0] + fn[1] * fb[1] + fn[2] * fb[2], un[0] * ub[0] + un[1] * ub[1] + un[2] * ub[2]);
    const float deg = std::acos(std::fmax(-1.0f, std::fmin(1.0f, c))) * 180 / 3.14159265f;
    if (moved) *moved = d;
    if (turnedDeg) *turnedDeg = deg;
    return !(d <= metres) || !(deg <= degrees);
}
// The proof's verdict bits (u2), named for the lines.
inline const char* mvv_unknown_name(uint32_t bits) {
    if (bits & 2) return "this frame's rows not recorded at its resolve (no resolve, or another frame's)";
    if (bits & 4) return "the frame before's rows not there (a frame missing)";
    if (bits & 8) return "last frame's inverse x this frame's previous not the identity within the limits";
    if (bits & 16) return "a camera cut (moved or turned past the limits since last frame)";
    return "?";
}

}  // namespace simqvfr::mv12
