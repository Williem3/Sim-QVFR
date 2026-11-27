// ACC's focus View: UE 4.26's View uniform buffer of an eye rewritten for that eye's focus view, at the API level (the
// D3D11-layer QVFR, docs/recon-acc.md "API-level QVFR + multi-view: fit"). The focus view keeps its eye's camera
// (quad/offaxis_focus.h) and differs in its projection and its pixels, so the eye's buffer is copied and
//   - every matrix that ends in clip space is multiplied by T, every matrix that starts there by T^-1, where
//     T = ViewToClip_eye^-1 ViewToClip_focus (the clip remap with the TAA jitter carried in the focus view's pixels),
//     and the previous frame's the same with the previous frame's remap;
//   - the screen-space matrices (input (sx d, sy d, d, 1)) by S T^-1 S^-1, S the projection's depth rows;
//   - the fields that follow the pixel rectangle are computed again as UE computes them (SV_Position to world, the
//     screen position scale and bias, the bilinear clamp, ScreenToViewSpace, the field of view angles);
//   - everything else (camera, lights, exposure, time, the TAA sample index) is the eye's.
// Each rule checked against UE's own values in both eyes' buffers from the 2026-11-15 census (formulas within 3e-7).
// Header-only: tests/acc_focus_view_test.cpp.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

#include "../../quad/offaxis_focus.h"

namespace acc::focus_view {

// [View layout] UE 4.26 FViewUniformShaderParameters, float4 vector indices (ACC 1.10.4; the 4096-byte InstancedView
// has the same first 256 vectors).
enum Vec : int {
    kTranslatedWorldToClip = 0,
    kWorldToClip = 4,
    kClipToWorld = 8,
    kViewToClip = 28,
    kViewToClipNoAA = 32,
    kClipToView = 36,
    kClipToTranslatedWorld = 40,
    kSvPositionToTranslatedWorld = 44,
    kScreenToWorld = 48,
    kScreenToTranslatedWorld = 52,
    kScreenToWorld2 = 56,  // a copy of ScreenToWorld in ACC's buffers
    kScreenPositionScaleBias = 66,
    kPrevProjection = 71,
    kPrevViewProj = 75,
    kPrevViewRotationProj = 79,
    kPrevViewToClip = 83,
    kPrevClipToView = 87,
    kPrevTranslatedWorldToClip = 91,
    kPrevInvViewProj = 114,
    kPrevScreenToTranslatedWorld = 118,
    kClipToPrevClip = 122,
    kTemporalAAJitter = 126,  // current xy, previous zw, in clip units
    kFieldOfViewWideAngles = 128,  // current xy, previous zw
    kViewRectMin = 129,
    kViewSizeAndInvSize = 130,
    kBufferSizeAndInvSize = 132,
    kBufferBilinearUVMinMax = 133,
    kScreenToViewSpace = 134,
    kRewrittenBelow = 135,  // every rewritten vector is below this
};

struct Params {
    simqvfr::ClipRemap now;   // eye clip -> focus clip, from the eye's NoAA projection (offaxis_focus.h clip_remap)
    simqvfr::ClipRemap prev;  // the previous frame's
    float rectMin[2] = {0, 0};  // the focus view's pixels in its target
    float size[2] = {0, 0};
    float buffer[2] = {0, 0};   // its target's size
    // The size the eye's jitter is a share of a pixel of (0: `size`, the focus view's own pixels). A View laid out for
    // reading the EYE's own textures gives the eye's drawn size, so its matrices carry the jitter the eye's depth had.
    float jitterSize[2] = {0, 0};
};

namespace detail {

struct M4 {
    double m[4][4] = {};
};

inline M4 load(const float* f, int vec) {
    M4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r.m[i][j] = f[(vec + i) * 4 + j];
    return r;
}

inline void store(float* f, int vec, const M4& a) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            f[(vec + i) * 4 + j] = static_cast<float>(a.m[i][j]);
}

inline M4 mul(const M4& a, const M4& b) {
    M4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double s = 0;
            for (int k = 0; k < 4; ++k)
                s += a.m[i][k] * b.m[k][j];
            r.m[i][j] = s;
        }
    return r;
}

// Gauss-Jordan with partial pivoting. False: singular.
inline bool invert(const M4& in, M4& out) {
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j)
            a[i][j] = j < 4 ? in.m[i][j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c]))
                p = r;
        if (std::fabs(a[p][c]) < 1e-30)
            return false;
        if (p != c)
            for (int j = 0; j < 8; ++j) {
                const double t = a[c][j];
                a[c][j] = a[p][j];
                a[p][j] = t;
            }
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j)
            a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c && a[r][c] != 0) {
                const double f = a[r][c];
                for (int j = 0; j < 8; ++j)
                    a[r][j] -= f * a[c][j];
            }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out.m[i][j] = a[i][j + 4];
    return true;
}

// The clip remap as a matrix for row vectors: clip' = clip R.
inline M4 remap_matrix(const simqvfr::ClipRemap& r) {
    M4 m;
    m.m[0][0] = r.a;
    m.m[1][1] = r.c;
    m.m[2][2] = 1;
    m.m[3][0] = r.b;
    m.m[3][1] = r.d;
    m.m[3][3] = 1;
    return m;
}

// Screen input (sx d, sy d, d, 1) -> clip, from the projection's depth rows.
inline M4 screen_matrix(const M4& p) {
    M4 s;
    s.m[0][0] = 1;
    s.m[1][1] = 1;
    s.m[2][2] = p.m[2][2];
    s.m[2][3] = 1;
    s.m[3][2] = p.m[3][2];
    return s;
}

// SV_Position (pixels in the target) -> clip for a view at `rectMin`, `size`.
inline M4 sv_to_clip(const float (&rectMin)[2], const float (&size)[2]) {
    M4 m;
    const double sx = 2.0 / size[0], sy = -2.0 / size[1];
    m.m[0][0] = sx;
    m.m[1][1] = sy;
    m.m[2][2] = 1;
    m.m[3][0] = -1 - rectMin[0] * sx;
    m.m[3][1] = 1 - rectMin[1] * sy;
    m.m[3][3] = 1;
    return m;
}

// UE's FViewMatrices::ComputeHalfFieldOfViewPerAxis, doubled: the angles from the view's centre ray to its right and
// top edge rays, through the NoAA projection's inverse (points on the near plane: reversed Z puts clip z 0 at infinity).
inline bool wide_angles(const M4& noAA, double& x, double& y) {
    M4 inv;
    if (!invert(noAA, inv))
        return false;
    const auto ray = [&](double cx, double cy, double (&out)[3]) {
        double v[4] = {};
        const double in[4] = {cx, cy, 1, 1};
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k)
                v[j] += in[k] * inv.m[k][j];
        const double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (int j = 0; j < 3; ++j)
            out[j] = v[j] / n;  // the w divide cancels in the normalisation (w > 0 on the near plane)
        return n > 0;
    };
    double c[3], r[3], u[3];
    if (!ray(0, 0, c) || !ray(1, 0, r) || !ray(0, 1, u))
        return false;
    const auto angle = [](const double (&p)[3], const double (&q)[3]) {
        double d = p[0] * q[0] + p[1] * q[1] + p[2] * q[2];
        d = d > 1 ? 1 : d < -1 ? -1 : d;
        return std::acos(d);
    };
    x = 2 * angle(c, r);
    y = 2 * angle(c, u);
    return true;
}

inline void set4(float* f, int vec, double x, double y, double z, double w) {
    f[vec * 4 + 0] = static_cast<float>(x);
    f[vec * 4 + 1] = static_cast<float>(y);
    f[vec * 4 + 2] = static_cast<float>(z);
    f[vec * 4 + 3] = static_cast<float>(w);
}

}  // namespace detail

// `out` (`floats` long, a copy of `eye` with the focus view's fields) for the focus view `p` of the View buffer `eye`
// (`floats` = 2048 for a View, 1024 for an InstancedView). False (`out` the eye's copy): too short, a degenerate size,
// or a projection that isn't of the expected shape or can't be inverted.
inline bool synthesize(const float* eye, std::size_t floats, const Params& p, float* out) {
    using namespace detail;
    if (out != eye)
        std::memcpy(out, eye, floats * sizeof(float));
    if (floats < static_cast<std::size_t>(kRewrittenBelow) * 4 || !(p.size[0] > 0) || !(p.size[1] > 0) ||
        !(p.buffer[0] > 0) || !(p.buffer[1] > 0))
        return false;
    const M4 noAAe = load(eye, kViewToClipNoAA), aaE = load(eye, kViewToClip), prevAAe = load(eye, kPrevViewToClip);
    float shape[16];
    for (int i = 0; i < 16; ++i)
        shape[i] = static_cast<float>(noAAe.m[i / 4][i % 4]);
    if (!simqvfr::projection_shape(shape))
        return false;
    const float* eyeSize = eye + kViewSizeAndInvSize * 4;
    const float* jit = eye + kTemporalAAJitter * 4;
    // The jitter in the focus view's own pixels: the eye's sub-pixel offset, the same fraction of a focus pixel.
    const double jw = p.jitterSize[0] > 0 ? p.jitterSize[0] : p.size[0], jh = p.jitterSize[1] > 0 ? p.jitterSize[1] : p.size[1];
    const double jx = jit[0] * eyeSize[0] / jw, jy = jit[1] * eyeSize[1] / jh;
    const double pjx = jit[2] * eyeSize[0] / jw, pjy = jit[3] * eyeSize[1] / jh;

    const M4 r = remap_matrix(p.now), rp = remap_matrix(p.prev);
    M4 noAAf = mul(noAAe, r), aaF = noAAf;
    aaF.m[2][0] += jx;
    aaF.m[2][1] += jy;
    M4 prevNoAAe = prevAAe;
    prevNoAAe.m[2][0] -= jit[2];
    prevNoAAe.m[2][1] -= jit[3];
    M4 prevNoAAf = mul(prevNoAAe, rp), prevAAf = prevNoAAf;
    prevAAf.m[2][0] += pjx;
    prevAAf.m[2][1] += pjy;

    M4 aaEinv, prevAAeInv, t, tInv, tp, tpInv, rInv;
    if (!invert(aaE, aaEinv) || !invert(prevAAe, prevAAeInv) || !invert(remap_matrix(p.now), rInv))
        return false;
    t = mul(aaEinv, aaF);
    tp = mul(prevAAeInv, prevAAf);
    if (!invert(t, tInv) || !invert(tp, tpInv))
        return false;
    const M4 s = screen_matrix(noAAe);
    M4 sInv;
    if (!invert(s, sInv))
        return false;
    const M4 q = mul(mul(s, tInv), sInv), qp = mul(mul(s, tpInv), sInv);

    const auto right = [&](int vec, const M4& by) { store(out, vec, mul(load(eye, vec), by)); };
    const auto left = [&](int vec, const M4& by) { store(out, vec, mul(by, load(eye, vec))); };
    right(kTranslatedWorldToClip, t);
    right(kWorldToClip, t);
    left(kClipToWorld, tInv);
    store(out, kViewToClip, aaF);
    store(out, kViewToClipNoAA, noAAf);
    left(kClipToView, tInv);
    left(kClipToTranslatedWorld, tInv);
    store(out, kSvPositionToTranslatedWorld, mul(sv_to_clip(p.rectMin, p.size), load(out, kClipToTranslatedWorld)));
    left(kScreenToWorld, q);
    left(kScreenToTranslatedWorld, q);
    left(kScreenToWorld2, q);
    store(out, kPrevProjection, prevAAf);
    right(kPrevViewProj, tp);
    right(kPrevViewRotationProj, tp);
    store(out, kPrevViewToClip, prevAAf);
    left(kPrevClipToView, tpInv);
    right(kPrevTranslatedWorldToClip, tp);
    left(kPrevInvViewProj, tpInv);
    left(kPrevScreenToTranslatedWorld, qp);
    store(out, kClipToPrevClip, mul(mul(rInv, load(eye, kClipToPrevClip)), rp));  // UE builds it from NoAA projections
    set4(out, kTemporalAAJitter, jx, jy, pjx, pjy);
    double ax = 0, ay = 0, pax = 0, pay = 0;
    if (!wide_angles(noAAf, ax, ay) || !wide_angles(prevNoAAf, pax, pay))
        return false;
    set4(out, kFieldOfViewWideAngles, ax, ay, pax, pay);
    const double w = p.size[0], h = p.size[1], bw = p.buffer[0], bh = p.buffer[1], x0 = p.rectMin[0], y0 = p.rectMin[1];
    set4(out, kViewRectMin, x0, y0, 0, 0);
    set4(out, kViewSizeAndInvSize, w, h, 1 / w, 1 / h);
    set4(out, kBufferSizeAndInvSize, bw, bh, 1 / bw, 1 / bh);
    set4(out, kScreenPositionScaleBias, w / (2 * bw), -h / (2 * bh), (h / 2 + y0) / bh, (w / 2 + x0) / bw);
    set4(out, kBufferBilinearUVMinMax, (x0 + 0.5) / bw, (y0 + 0.5) / bh, (x0 + w - 0.5) / bw, (y0 + h - 0.5) / bh);
    const M4 c = load(out, kClipToView);
    set4(out, kScreenToViewSpace, 2 * bw / w * c.m[0][0], -2 * bh / h * c.m[1][1], -(1 + 2 * x0 / w) * c.m[0][0],
         (1 + 2 * y0 / h) * c.m[1][1]);
    return true;
}

// ---- A draw's own matrices, composed by the game with the eye's projection and pixels -------------------------------
// UE's deferred decals and ACC's AO volumes (a box drawn on depth) carry two matrices outside the View, each made on the
// CPU from the eye's projection: the vertex shader's box -> clip, and the pixel shader's (SV_Position x, y, device depth,
// 1) -> box, the first one's inverse through the eye's pixel rectangle. Drawn again for a focus view with both as the
// game wrote them, the box lands where it is in the EYE's clip space and each focus pixel is taken for the eye pixel of
// the same number: the volume's shading at the wrong place (capture acc_artefact_frame4578, 2026-11-23, events 17152 /
// 17159: the same clip positions in both draws; sharp black wedges in the focus view's AO).

// The eye's clip -> the focus view's as their Views have it, TAA jitter included: x' = a x + b w, y' = c y + d w.
inline simqvfr::ClipRemap view_remap(const float* eyeView, const float* focusView) {
    const float* e = eyeView + kViewToClip * 4;
    const float* f = focusView + kViewToClip * 4;
    simqvfr::ClipRemap r;
    r.a = static_cast<double>(f[0]) / e[0];
    r.c = static_cast<double>(f[5]) / e[5];
    r.b = f[8] - r.a * e[8];
    r.d = f[9] - r.c * e[9];
    return r;
}

// `m` (16 floats, row vectors) has the shape of anything -> clip under UE's reversed infinite projection of near plane
// `nearPlane`: clip z is the near plane for every point, and x, y, w are independent.
inline bool to_clip_shape(const float* m, double nearPlane) {
    if (m[2] != 0 || m[6] != 0 || m[10] != 0 || !(nearPlane > 0) || !(std::fabs(m[14] - nearPlane) <= 1e-5 * nearPlane))
        return false;
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(m[i]))
            return false;
    const double a[3][3] = {{m[0], m[1], m[3]}, {m[4], m[5], m[7]}, {m[8], m[9], m[11]}};
    const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                       a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    return std::isfinite(det) && det != 0;
}

// `s` (16 floats) has the shape of (SV_Position x, y, device depth, 1) -> anything homogeneous: its w is depth / near.
inline bool from_sv_depth_shape(const float* s, double nearPlane) {
    if (s[3] != 0 || s[7] != 0 || s[15] != 0 || !(nearPlane > 0) || !(std::fabs(s[11] * nearPlane - 1) <= 1e-4))
        return false;
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(s[i]))
            return false;
    return true;
}

// `fromSv` takes back what `toClip` does, through the eye's pixel rectangle: points of the box, put through `toClip`
// and onto the eye's pixels, come back as themselves.
inline bool box_matrices_pair(const float* toClip, const float* fromSv, const float (&eyeRectMin)[2], const float (&eyeSize)[2]) {
    static constexpr double kPoints[4][3] = {{0.3, -0.2, 0.5}, {-0.6, 0.4, -0.1}, {0.1, 0.7, 0.2}, {-0.4, -0.5, -0.7}};
    for (const auto& p : kPoints) {
        double c[4], q[4];
        for (int j = 0; j < 4; ++j)
            c[j] = p[0] * toClip[j] + p[1] * toClip[4 + j] + p[2] * toClip[8 + j] + toClip[12 + j];
        if (std::fabs(c[3]) < 1e-9)
            return false;
        const double px = eyeRectMin[0] + (c[0] / c[3] + 1) * eyeSize[0] / 2, py = eyeRectMin[1] + (1 - c[1] / c[3]) * eyeSize[1] / 2;
        const double depth = c[2] / c[3];
        for (int j = 0; j < 4; ++j)
            q[j] = px * fromSv[j] + py * fromSv[4 + j] + depth * fromSv[8 + j] + fromSv[12 + j];
        if (std::fabs(q[3]) < 1e-12)
            return false;
        for (int j = 0; j < 3; ++j)
            if (!(std::fabs(q[j] / q[3] - p[j]) <= 2e-3))
                return false;
    }
    return true;
}

// `m` (anything -> the eye's clip) for the focus view: m R, into `out` (may be `m`).
inline void to_clip_for_focus(const float* m, const simqvfr::ClipRemap& r, float* out) {
    for (int k = 0; k < 4; ++k) {
        const double x = m[k * 4], y = m[k * 4 + 1], w = m[k * 4 + 3];
        out[k * 4] = static_cast<float>(r.a * x + r.b * w);
        out[k * 4 + 1] = static_cast<float>(r.c * y + r.d * w);
        out[k * 4 + 2] = m[k * 4 + 2];
        out[k * 4 + 3] = m[k * 4 + 3];
    }
}

// `s` ((SV_Position x, y, device depth, 1) of the EYE's pixels -> anything) for the focus view's pixels: each focus
// pixel taken to the eye pixel of the same scene point first (depth is the same in both), into `out` (may be `s`).
inline void from_sv_depth_for_focus(const float* s, const simqvfr::ClipRemap& r, const float (&eyeRectMin)[2],
                                    const float (&eyeSize)[2], const float (&focusRectMin)[2], const float (&focusSize)[2],
                                    float* out) {
    const double kx = eyeSize[0] / (r.a * focusSize[0]), ky = eyeSize[1] / (r.c * focusSize[1]);
    const double ox = eyeRectMin[0] + eyeSize[0] / 2 * (1 - (1 + r.b) / r.a) - kx * focusRectMin[0];
    const double oy = eyeRectMin[1] + eyeSize[1] / 2 * (1 - (1 - r.d) / r.c) - ky * focusRectMin[1];
    for (int j = 0; j < 4; ++j) {
        const double s0 = s[j], s1 = s[4 + j], s3 = s[12 + j];
        out[j] = static_cast<float>(kx * s0);
        out[4 + j] = static_cast<float>(ky * s1);
        out[8 + j] = s[8 + j];
        out[12 + j] = static_cast<float>(s3 + ox * s0 + oy * s1);
    }
}

}  // namespace acc::focus_view
