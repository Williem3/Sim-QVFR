// Offline check of ACC's focus View synthesis (games/acc/focus_view.h) on a View buffer built as UE 4.26 builds one: a
// camera, an off-axis jittered projection, a previous frame and a pixel rectangle.
//   - The identity remap at the eye's own rectangle gives the eye's buffer back.
//   - A focus box (quad/offaxis_focus.h) away from the centre: a point projects to its focus pixel (with the jitter
//     in focus pixels), SV_Position and the screen position lead back to the point, the screen position scale and bias
//     land on the same pixel, ClipToPrevClip agrees with the previous frame's focus projection, the field of view
//     angles are the focus frustum's.
//   - Refusals: no size, a matrix that isn't a projection.
// `sim_qvfr_tests acc_focus_view_test <folder>`: also every View buffer saved by the API probe (acc-view-ub-*.bin of
// 8192 or 4096 bytes with a projection) through the identity remap, against UE's own fields (the game's data: local).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "games/acc/focus_view.h"

namespace fv = acc::focus_view;
using fv::detail::M4;
using fv::detail::mul;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

M4 inv(const M4& a) {
    M4 r;
    fv::detail::invert(a, r);
    return r;
}

M4 translate(double x, double y, double z) {
    M4 t;
    for (int i = 0; i < 4; ++i)
        t.m[i][i] = 1;
    t.m[3][0] = x;
    t.m[3][1] = y;
    t.m[3][2] = z;
    return t;
}

// A rotation (yaw about the up axis, then pitch) as UE's TranslatedWorldToView for row vectors.
M4 rotation(double yaw, double pitch) {
    M4 a, b;
    a.m[0][0] = std::cos(yaw);
    a.m[0][2] = -std::sin(yaw);
    a.m[1][1] = 1;
    a.m[2][0] = std::sin(yaw);
    a.m[2][2] = std::cos(yaw);
    a.m[3][3] = 1;
    b.m[0][0] = 1;
    b.m[1][1] = std::cos(pitch);
    b.m[1][2] = std::sin(pitch);
    b.m[2][1] = -std::sin(pitch);
    b.m[2][2] = std::cos(pitch);
    b.m[3][3] = 1;
    return mul(a, b);
}

// UE's reversed-Z infinite projection (row vectors, w = z) with an x/y offset.
M4 projection(double sx, double sy, double ox, double oy, double nearZ) {
    M4 p;
    p.m[0][0] = sx;
    p.m[1][1] = sy;
    p.m[2][0] = ox;
    p.m[2][1] = oy;
    p.m[2][3] = 1;
    p.m[3][2] = nearZ;
    return p;
}

struct Eye {
    M4 view, prevView, noAA, prevNoAA;
    double pvt[3], prevPvt[3];
    double jitterPx[2], prevJitterPx[2];
    float rectMin[2], size[2], buffer[2];
};

void put(std::vector<float>& f, int vec, const M4& m) { fv::detail::store(f.data(), vec, m); }
void put4(std::vector<float>& f, int vec, double x, double y, double z, double w) { fv::detail::set4(f.data(), vec, x, y, z, w); }

double angle_between(double ax, double ay, double bx, double by) {
    const double na = std::sqrt(ax * ax + ay * ay + 1), nb = std::sqrt(bx * bx + by * by + 1);
    return std::acos((ax * bx + ay * by + 1) / (na * nb));
}

// The fields focus_view rewrites, as UE fills them (independent of the module's own formulas where it matters: the
// field of view from tangents, the rectangle fields from their definitions).
std::vector<float> build(const Eye& e) {
    std::vector<float> f(2048, 0.0f);
    for (size_t i = 0; i < f.size(); ++i)
        f[i] = static_cast<float>(0.001 * (static_cast<double>(i % 97) - 48));  // other fields: arbitrary, must stay
    const double jx = 2 * e.jitterPx[0] / e.size[0], jy = -2 * e.jitterPx[1] / e.size[1];
    const double pjx = 2 * e.prevJitterPx[0] / e.size[0], pjy = -2 * e.prevJitterPx[1] / e.size[1];
    M4 aa = e.noAA, prevAA = e.prevNoAA;
    aa.m[2][0] += jx;
    aa.m[2][1] += jy;
    prevAA.m[2][0] += pjx;
    prevAA.m[2][1] += pjy;
    const M4 toTw = translate(e.pvt[0], e.pvt[1], e.pvt[2]), toPrevTw = translate(e.prevPvt[0], e.prevPvt[1], e.prevPvt[2]);
    const M4 twToClip = mul(e.view, aa), wToClip = mul(toTw, twToClip);
    put(f, fv::kTranslatedWorldToClip, twToClip);
    put(f, fv::kWorldToClip, wToClip);
    put(f, fv::kClipToWorld, inv(wToClip));
    put(f, fv::kViewToClip, aa);
    put(f, fv::kViewToClipNoAA, e.noAA);
    put(f, fv::kClipToView, inv(aa));
    put(f, fv::kClipToTranslatedWorld, inv(twToClip));
    put(f, fv::kSvPositionToTranslatedWorld, mul(fv::detail::sv_to_clip(e.rectMin, e.size), inv(twToClip)));
    const M4 s = fv::detail::screen_matrix(e.noAA);
    put(f, fv::kScreenToWorld, mul(s, inv(wToClip)));
    put(f, fv::kScreenToTranslatedWorld, mul(s, inv(twToClip)));
    put(f, fv::kScreenToWorld2, mul(s, inv(wToClip)));
    const M4 prevTwToClip = mul(e.prevView, prevAA), prevViewProj = mul(toPrevTw, prevTwToClip);
    put(f, fv::kPrevProjection, prevAA);
    put(f, fv::kPrevViewProj, prevViewProj);
    put(f, fv::kPrevViewRotationProj, prevTwToClip);
    put(f, fv::kPrevViewToClip, prevAA);
    put(f, fv::kPrevClipToView, inv(prevAA));
    put(f, fv::kPrevTranslatedWorldToClip, prevTwToClip);
    put(f, fv::kPrevInvViewProj, inv(prevViewProj));
    put(f, fv::kPrevScreenToTranslatedWorld, mul(s, inv(prevTwToClip)));
    const M4 d = translate(e.prevPvt[0] - e.pvt[0], e.prevPvt[1] - e.pvt[1], e.prevPvt[2] - e.pvt[2]);
    put(f, fv::kClipToPrevClip, mul(mul(inv(mul(e.view, e.noAA)), d), mul(e.prevView, e.prevNoAA)));
    put4(f, fv::kTemporalAAJitter, jx, jy, pjx, pjy);
    const auto fov = [](const M4& p, double& ax, double& ay) {
        const double cx = -p.m[2][0] / p.m[0][0], cy = -p.m[2][1] / p.m[1][1];
        ax = 2 * angle_between(cx, cy, (1 - p.m[2][0]) / p.m[0][0], cy);
        ay = 2 * angle_between(cx, cy, cx, (1 - p.m[2][1]) / p.m[1][1]);
    };
    double ax, ay, pax, pay;
    fov(e.noAA, ax, ay);
    fov(e.prevNoAA, pax, pay);
    put4(f, fv::kFieldOfViewWideAngles, ax, ay, pax, pay);
    const double w = e.size[0], h = e.size[1], bw = e.buffer[0], bh = e.buffer[1], x0 = e.rectMin[0], y0 = e.rectMin[1];
    put4(f, fv::kViewRectMin, x0, y0, 0, 0);
    put4(f, fv::kViewSizeAndInvSize, w, h, 1 / w, 1 / h);
    put4(f, fv::kBufferSizeAndInvSize, bw, bh, 1 / bw, 1 / bh);
    put4(f, fv::kScreenPositionScaleBias, w / (2 * bw), -h / (2 * bh), (h / 2 + y0) / bh, (w / 2 + x0) / bw);
    put4(f, fv::kBufferBilinearUVMinMax, (x0 + 0.5) / bw, (y0 + 0.5) / bh, (x0 + w - 0.5) / bw, (y0 + h - 0.5) / bh);
    const M4 c = inv(aa);
    put4(f, fv::kScreenToViewSpace, 2 * bw / w * c.m[0][0], -2 * bh / h * c.m[1][1], -(1 + 2 * x0 / w) * c.m[0][0],
         (1 + 2 * y0 / h) * c.m[1][1]);
    return f;
}

// Largest difference relative to each vector's own size (matrices: their four rows together).
double worst(const std::vector<float>& a, const std::vector<float>& b, int& at) {
    double worstErr = 0;
    at = -1;
    for (int v = 0; v < static_cast<int>(a.size() / 4); ++v) {
        double scale = 0, diff = 0;
        for (int k = 0; k < 4; ++k) {
            scale = std::fmax(scale, std::fabs(b[v * 4 + k]));
            diff = std::fmax(diff, std::fabs(static_cast<double>(a[v * 4 + k]) - b[v * 4 + k]));
        }
        const double err = diff / std::fmax(scale, 1e-6);
        if (err > worstErr) {
            worstErr = err;
            at = v;
        }
    }
    return worstErr;
}

void row(const double (&in)[4], const M4& m, double (&out)[4]) {
    for (int j = 0; j < 4; ++j) {
        out[j] = 0;
        for (int k = 0; k < 4; ++k)
            out[j] += in[k] * m.m[k][j];
    }
}

M4 load(const std::vector<float>& f, int vec) { return fv::detail::load(f.data(), vec); }
const float* vec4(const std::vector<float>& f, int vec) { return f.data() + vec * 4; }

void real_views(const std::filesystem::path& folder) {
    int files = 0, passed = 0;
    double worstAll = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        const auto name = entry.path().filename().string();
        if (name.rfind("acc-view-ub-", 0) != 0 || entry.path().extension() != ".bin")
            continue;
        const auto size = entry.file_size(ec);
        if (size != 8192 && size != 4096)
            continue;
        std::vector<float> eye(size / 4);
        std::ifstream(entry.path(), std::ios::binary).read(reinterpret_cast<char*>(eye.data()), static_cast<std::streamsize>(size));
        float shape[16];
        for (int i = 0; i < 16; ++i)
            shape[i] = eye[fv::kViewToClipNoAA * 4 + i];
        if (!simqvfr::projection_shape(shape))
            continue;
        ++files;
        fv::Params p;
        std::memcpy(p.rectMin, vec4(eye, fv::kViewRectMin), sizeof(p.rectMin));
        std::memcpy(p.size, vec4(eye, fv::kViewSizeAndInvSize), sizeof(p.size));
        std::memcpy(p.buffer, vec4(eye, fv::kBufferSizeAndInvSize), sizeof(p.buffer));
        std::vector<float> out(eye.size());
        int at = -1;
        const bool ok = fv::synthesize(eye.data(), eye.size(), p, out.data());
        const double err = ok ? worst(out, eye, at) : 1;
        worstAll = std::fmax(worstAll, err);
        if (ok && err < 2e-5)
            ++passed;
        else if (files - passed <= 5)
            std::printf("     %s: %s, worst vector %d rel %.2e\n", name.c_str(), ok ? "differs" : "refused", at, err);
    }
    char what[200];
    std::snprintf(what, sizeof(what), "real View buffers through the identity remap: %d of %d as UE wrote them (worst rel %.2e)",
                  passed, files, worstAll);
    check(files > 0 && passed == files, what);
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    Eye e{};
    e.view = rotation(0.7, -0.15);
    e.prevView = rotation(0.703, -0.149);
    e.noAA = projection(0.8159, 1.01596, 0.16857, 0.0, 10.0);
    e.prevNoAA = projection(0.8159, 1.01596, 0.16857, 0.0, 10.0);
    e.pvt[0] = 144971.0;
    e.pvt[1] = 52982.0;
    e.pvt[2] = 2384.0;
    e.prevPvt[0] = 144940.0;
    e.prevPvt[1] = 52908.0;
    e.prevPvt[2] = 2389.0;
    e.jitterPx[0] = -0.4375;
    e.jitterPx[1] = 0.3889;
    e.prevJitterPx[0] = 0.375;
    e.prevJitterPx[1] = 0.0556;
    e.rectMin[0] = 0;
    e.rectMin[1] = 0;
    e.size[0] = 3462;
    e.size[1] = 2781;
    e.buffer[0] = 6928;
    e.buffer[1] = 2784;
    const std::vector<float> eye = build(e);

    // Identity: the eye's own view back.
    {
        fv::Params p;
        std::memcpy(p.rectMin, e.rectMin, sizeof(p.rectMin));
        std::memcpy(p.size, e.size, sizeof(p.size));
        std::memcpy(p.buffer, e.buffer, sizeof(p.buffer));
        std::vector<float> out(eye.size());
        int at = -1;
        const bool ok = fv::synthesize(eye.data(), eye.size(), p, out.data());
        const double err = worst(out, eye, at);
        char what[160];
        std::snprintf(what, sizeof(what), "identity remap at the eye's rectangle gives the eye's View back (worst rel %.2e at "
                      "vector %d)", err, at);
        check(ok && err < 2e-5, what);
    }

    // A focus box of 30% x 30% of the eye's tangent span, up and to the right, at 1600x1200 in its own 1600x1200 target.
    float eyeP[16], focusP[16];
    for (int i = 0; i < 16; ++i)
        eyeP[i] = static_cast<float>(e.noAA.m[i / 4][i % 4]);
    simqvfr::FocusBox box;
    check(simqvfr::focus_projection(eyeP, 0.3, 0.3, 0.25, 0.15, box, focusP), "the focus projection for the box");
    const simqvfr::ClipRemap remap = simqvfr::clip_remap(eyeP, focusP);
    fv::Params p;
    p.now = remap;
    p.prev = remap;
    p.size[0] = 1600;
    p.size[1] = 1200;
    p.buffer[0] = 1600;
    p.buffer[1] = 1200;
    std::vector<float> f(eye.size());
    check(fv::synthesize(eye.data(), eye.size(), p, f.data()), "the focus View synthesized");

    // A translated-world point seen at view-space tangents (0.27, 0.12), 25 m ahead.
    const double depth = 2500;
    const double view[4] = {0.27 * depth, 0.12 * depth, depth, 1};
    double tw[4];
    row(view, inv(e.view), tw);
    double clip[4];
    row(tw, load(f, fv::kTranslatedWorldToClip), clip);
    const double ndcX = clip[0] / clip[3], ndcY = clip[1] / clip[3];
    const double jx = 2 * e.jitterPx[0] / p.size[0], jy = -2 * e.jitterPx[1] / p.size[1];
    const double wantX = focusP[0] * 0.27 + focusP[8] + jx, wantY = focusP[5] * 0.12 + focusP[9] + jy;
    char what[200];
    std::snprintf(what, sizeof(what), "a point projects through the focus TranslatedWorldToClip to the focus projection's NDC "
                  "(%.6f, %.6f; want %.6f, %.6f), the jitter in focus pixels", ndcX, ndcY, wantX, wantY);
    check(std::fabs(ndcX - wantX) < 1e-5 && std::fabs(ndcY - wantY) < 1e-5 && std::fabs(clip[3] - depth) < 1e-2, what);

    // SV_Position back to the point.
    const double px = p.rectMin[0] + (ndcX + 1) / 2 * p.size[0], py = p.rectMin[1] + (1 - ndcY) / 2 * p.size[1];
    const double sv[4] = {px, py, clip[2] / clip[3], 1};
    double back[4];
    row(sv, load(f, fv::kSvPositionToTranslatedWorld), back);
    const double ex = back[0] / back[3] - tw[0], ey = back[1] / back[3] - tw[1], ez = back[2] / back[3] - tw[2];
    std::snprintf(what, sizeof(what), "the focus pixel (%.2f, %.2f) through SvPositionToTranslatedWorld leads back to the point "
                  "(off by %.4f)", px, py, std::sqrt(ex * ex + ey * ey + ez * ez));
    check(std::sqrt(ex * ex + ey * ey + ez * ez) < 0.05, what);

    // The screen position (NDC x depth, depth, 1) through ScreenToTranslatedWorld.
    const double screen[4] = {ndcX * depth, ndcY * depth, depth, 1};
    row(screen, load(f, fv::kScreenToTranslatedWorld), back);
    const double sx = back[0] / back[3] - tw[0], sy = back[1] / back[3] - tw[1], sz = back[2] / back[3] - tw[2];
    check(std::sqrt(sx * sx + sy * sy + sz * sz) < 0.05, "the screen position through ScreenToTranslatedWorld leads back to it");

    // ScreenPositionScaleBias: NDC to buffer UV, the same pixel.
    const float* ssb = vec4(f, fv::kScreenPositionScaleBias);
    const double u = ndcX * ssb[0] + ssb[3], v = ndcY * ssb[1] + ssb[2];
    check(std::fabs(u * p.buffer[0] - px) < 1e-2 && std::fabs(v * p.buffer[1] - py) < 1e-2,
          "the screen position scale and bias land on the same focus pixel");

    // ClipToPrevClip: the NoAA focus clip of the point to its previous frame's focus clip.
    double noAAclip[4], prevClip[4], wantPrev[4], prevTw[4];
    {
        double vv[4];
        row(tw, e.view, vv);
        row(vv, load(f, fv::kViewToClipNoAA), noAAclip);
        row(noAAclip, load(f, fv::kClipToPrevClip), prevClip);
        const M4 d = translate(e.prevPvt[0] - e.pvt[0], e.prevPvt[1] - e.pvt[1], e.prevPvt[2] - e.pvt[2]);
        row(tw, d, prevTw);
        double pv[4];
        row(prevTw, e.prevView, pv);
        M4 prevFocusNoAA = mul(e.prevNoAA, fv::detail::remap_matrix(p.prev));
        row(pv, prevFocusNoAA, wantPrev);
    }
    std::snprintf(what, sizeof(what), "ClipToPrevClip takes the focus clip to the previous frame's focus clip (%.6f vs %.6f)",
                  prevClip[0] / prevClip[3], wantPrev[0] / wantPrev[3]);
    check(std::fabs(prevClip[0] / prevClip[3] - wantPrev[0] / wantPrev[3]) < 1e-5 &&
              std::fabs(prevClip[1] / prevClip[3] - wantPrev[1] / wantPrev[3]) < 1e-5,
          what);

    // The field of view angles: the focus frustum's.
    {
        const double cx = -focusP[8] / focusP[0], cy = -focusP[9] / focusP[5];
        const double ax = 2 * angle_between(cx, cy, (1 - focusP[8]) / focusP[0], cy);
        const double ay = 2 * angle_between(cx, cy, cx, (1 - focusP[9]) / focusP[5]);
        const float* a = vec4(f, fv::kFieldOfViewWideAngles);
        std::snprintf(what, sizeof(what), "the field of view angles are the focus frustum's (%.5f, %.5f; want %.5f, %.5f)", a[0],
                      a[1], ax, ay);
        check(std::fabs(a[0] - ax) < 1e-5 && std::fabs(a[1] - ay) < 1e-5, what);
    }

    // The rest of the buffer is the eye's.
    {
        bool same = true;
        for (size_t i = fv::kRewrittenBelow * 4; i < eye.size(); ++i)
            same = same && f[i] == eye[i];
        for (const int vec : {60, 61, 62, 65, 67, 70, 95, 99, 131, 135})
            for (int k = 0; k < 4; ++k)
                same = same && f[vec * 4 + k] == eye[vec * 4 + k];
        check(same, "the camera, origins, view directions and every field past the rectangle are the eye's");
    }

    // Refusals.
    {
        fv::Params none;
        std::vector<float> out(eye.size());
        check(!fv::synthesize(eye.data(), eye.size(), none, out.data()) && out == eye, "no size: refused, the eye's copy");
        std::vector<float> flat(eye);
        std::memset(flat.data() + fv::kViewToClipNoAA * 4, 0, 16 * sizeof(float));
        check(!fv::synthesize(flat.data(), flat.size(), p, out.data()), "no projection: refused");
        check(!fv::synthesize(eye.data(), 100, p, out.data()), "a buffer too short: refused");
    }

    if (argc > 1)
        real_views(argv[1]);
    std::printf("%s\n", failures ? "acc_focus_view_test: FAILED" : "acc_focus_view_test: all passed");
    return failures ? 1 : 0;
}
