// Offline check of the SCS games' DLSS probe's pure parts (games/scssoftware/dlss_probe_math.h): a camera's projection,
// view-projection and per-object world-view-projection are each read as what they are, by rows or by columns, with the
// located FOV's tangents, the off-centre terms and the camera's place; a view and a world matrix as rigid / similarity;
// junk as nothing. The half-pixel nudge reads as -0.5 px, the nudge statistics find their lag, and the post chain's
// write log tells a history read from a target rebound since.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "games/scssoftware/dlss_probe_math.h"
#include "test_util.h"

namespace {

namespace pm = scs::probe_math;
using M = double[4][4];

void mul(const M& a, const M& b, M& out) {
    M t;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            t[r][c] = 0;
            for (int k = 0; k < 4; ++k)
                t[r][c] += a[r][k] * b[k][c];
        }
    std::memcpy(out, t, sizeof(t));
}

void store(const M& m, bool rows, float* out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[rows ? r * 4 + c : c * 4 + r] = static_cast<float>(m[r][c]);
}

// OpenXR's view space (x right, y up, looking down -z), D3D's clip (w = the distance ahead), reversed depth.
void projection(const float (&t)[4], double nearM, double farM, M& p) {
    const double a = 2 / (static_cast<double>(t[1]) - t[0]), c = (static_cast<double>(t[1]) + t[0]) / (t[1] - t[0]);
    const double b = 2 / (static_cast<double>(t[3]) - t[2]), d = (static_cast<double>(t[3]) + t[2]) / (t[3] - t[2]);
    const double e = nearM / (farM - nearM), f = nearM * farM / (farM - nearM);
    const M m = {{a, 0, c, 0}, {0, b, d, 0}, {0, 0, e, f}, {0, 0, -1, 0}};
    std::memcpy(p, m, sizeof(m));
}

// A turn about y by `yaw` and about x by `pitch`, as rows.
void turn(double yaw, double pitch, double (&r)[3][3]) {
    const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    const double ry[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
    const double rx[3][3] = {{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            r[i][j] = 0;
            for (int k = 0; k < 3; ++k)
                r[i][j] += ry[i][k] * rx[k][j];
        }
}

bool tangents_are(const pm::Shape& s, const float (&t)[4], double tol) {
    for (int i = 0; i < 4; ++i)
        if (!close_to(s.tan[i], t[i], tol))
            return false;
    return true;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const float left[4] = {-1.2f, 0.95f, -1.1f, 0.9f};  // a left eye's tangents l, r, d, u
    const float right[4] = {-0.95f, 1.2f, -1.1f, 0.9f};
    M p;
    projection(left, 0.1, 5000, p);
    float f[16];

    // The projection itself, by rows and by columns.
    for (const bool rows : {true, false}) {
        store(p, rows, f);
        const pm::Shape s = pm::classify(f);
        double expected[2];
        pm::located_centre(left, expected);
        check(s.kind == pm::Kind::projection && s.rows == rows && tangents_are(s, left, 1e-5) &&
                  close_to(s.centre[0], expected[0], 1e-6) && close_to(s.centre[1], expected[1], 1e-6),
              rows ? "a projection by rows: its tangents and centre" : "a projection by columns: the same");
        check(s.depth && close_to(s.nearM, 0.1, 1e-4) && close_to(s.farM, 5000, 1) && s.depthB > 0,
              "its depth planes: 0.1 to 5000 m, reversed");
    }

    // A view-projection: the camera turned and moved; its place comes out in world units.
    double rot[3][3];
    turn(0.52, -0.1, rot);
    const double cam[3] = {12, -3, 8.8};
    M view = {};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j)
            view[i][j] = rot[j][i];  // R^T
        view[i][3] = -(rot[0][i] * cam[0] + rot[1][i] * cam[1] + rot[2][i] * cam[2]);
    }
    view[3][3] = 1;
    M vp;
    mul(p, view, vp);
    for (const bool rows : {true, false}) {
        store(vp, rows, f);
        const pm::Shape s = pm::classify(f);
        check(s.kind == pm::Kind::clip && s.rows == rows && tangents_are(s, left, 1e-4) && s.haveCamera &&
                  close_to(s.camera[0], 12, 1e-2) && close_to(s.camera[1], -3, 1e-2) && close_to(s.camera[2], 8.8, 1e-2) &&
                  close_to(s.scale, 1, 1e-4),
              rows ? "a view-projection by rows: clip, the eye's tangents, the camera at 12,-3,8.8"
                   : "a view-projection by columns: the same");
    }
    store(view, true, f);
    {
        const pm::Shape s = pm::classify(f);
        check(s.kind == pm::Kind::rigid && close_to(s.camera[0], 12, 1e-3) && close_to(s.camera[2], 8.8, 1e-3),
              "the view matrix alone: rigid, its inverse's origin the camera");
    }

    // A per-object world-view-projection: the world part turned, scaled 2.5 and moved keeps the tangents; the camera
    // comes out in the object's space.
    double wr[3][3];
    turn(-1.1, 0.3, wr);
    M world = {};
    const double obj[3] = {100, 4, -40};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j)
            world[i][j] = 2.5 * wr[i][j];
        world[i][3] = obj[i];
    }
    world[3][3] = 1;
    M mvp;
    mul(vp, world, mvp);
    store(mvp, true, f);
    {
        const pm::Shape s = pm::classify(f);
        // The camera in the object's space: W^-1 (cam - obj) = R^T (cam - obj) / 2.5.
        double local[3];
        for (int i = 0; i < 3; ++i)
            local[i] = (wr[0][i] * (cam[0] - obj[0]) + wr[1][i] * (cam[1] - obj[1]) + wr[2][i] * (cam[2] - obj[2])) / 2.5;
        check(s.kind == pm::Kind::clip && tangents_are(s, left, 1e-4) && close_to(s.scale, 2.5, 1e-3) &&
                  close_to(s.camera[0], local[0], 1e-2) && close_to(s.camera[1], local[1], 1e-2) &&
                  close_to(s.camera[2], local[2], 1e-2),
              "a per-object MVP (world turned, scaled 2.5, moved): clip, the same tangents, the camera in object space");
    }
    store(world, true, f);
    {
        const pm::Shape s = pm::classify(f);
        check(s.kind == pm::Kind::similarity && close_to(s.scale, 2.5, 1e-4), "the world matrix alone: a similarity, scale 2.5");
    }
    // A world matrix squashed on one axis: no camera in the MVP (its screen axes aren't perpendicular any more).
    M squash = {};
    std::memcpy(squash, world, sizeof(M));
    for (int i = 0; i < 3; ++i)
        squash[i][1] *= 0.5;
    M mvpSquashed;
    mul(vp, squash, mvpSquashed);
    store(mvpSquashed, true, f);
    check(pm::classify(f).kind != pm::Kind::clip, "an MVP whose world part squashes one axis: not taken for a camera");

    // Not matrices: zeros, the unit rows, plain numbers.
    {
        const float zeros[16] = {};
        const float numbers[16] = {1, 1, 1, 1, 5192, 4168, 1, 1, 0.5f, 0.25f, 3, 7, 2.70692f, 3.66836f, 5.02198f, 1};
        check(pm::classify(zeros).kind == pm::Kind::none, "zeros: nothing");
        check(pm::classify(numbers).kind == pm::Kind::none, "a full-screen pass's size and rectangle rows: nothing");
    }

    // A range: a junk row, the view-projection at row 1, a 3x4 world (rows 5-7), junk.
    {
        std::vector<float> range(4 * 10, 0.0f);
        range[0] = 5192;
        range[1] = 4168;
        range[2] = range[3] = 1;
        store(vp, true, &range[4]);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                range[(5 + r) * 4 + c] = static_cast<float>(world[r][c]);
        range[8 * 4] = 0.3f;
        range[9 * 4 + 1] = 7;
        const std::vector<pm::Hit> hits = pm::scan_rows(range.data(), 10);
        check(hits.size() == 2 && hits[0].row == 1 && hits[0].shape.kind == pm::Kind::clip && hits[1].row == 5 &&
                  hits[1].shape.kind == pm::Kind::similarity && hits[1].shape.rowCount == 3,
              "a range: the view-projection at row 1, the 3x4 world at row 5, nothing else");
        double px[2];
        check(pm::centre_offset_px(hits, left, 5192, 4168, px) && close_to(px[0], 0, 1e-3) && close_to(px[1], 0, 1e-3),
              "its centre against the located FOV: 0 px");
    }

    // The nudge: rendered with the FOV moved half a pixel right and up: -0.5 px on each axis.
    {
        const unsigned w = 5192, h = 4168;
        const double dx = 0.5 * (left[1] - left[0]) / w, dy = 0.5 * (left[3] - left[2]) / h;
        const float moved[4] = {static_cast<float>(left[0] + dx), static_cast<float>(left[1] + dx),
                                static_cast<float>(left[2] + dy), static_cast<float>(left[3] + dy)};
        M pm2;
        projection(moved, 0.1, 5000, pm2);
        M vp2;
        mul(pm2, view, vp2);
        store(vp2, true, f);
        const std::vector<pm::Hit> hits = pm::scan_rows(f, 4);
        double px[2];
        check(pm::centre_offset_px(hits, left, w, h, px) && close_to(px[0], -0.5, 0.02) && close_to(px[1], -0.5, 0.02),
              "the half-pixel nudge right and up reads -0.5 px on both axes");
        char what[96];
        std::snprintf(what, sizeof(what), "  (measured %+.4f, %+.4f px)", px[0], px[1]);
        std::printf("%s\n", what);
    }

    // Which eye: the left eye's tangents match the left located view as they are, the right's only mirrored.
    {
        store(p, true, f);
        const pm::Shape s = pm::classify(f);
        const pm::FovMatch l = pm::compare_fov(s.tan, left), r = pm::compare_fov(s.tan, right);
        check(l.match && !l.mirrored && r.match && r.mirrored, "the left eye's camera: the left view as is, the right mirrored");
    }

    // The nudge statistics: the projection follows one locate late.
    {
        pm::NudgeStats stats;
        uint32_t lfsr = 0;
        int history[8] = {};
        int plus = 0;
        for (int frame = 0; frame < 120; ++frame) {
            for (int k = 7; k > 0; --k)
                history[k] = history[k - 1];
            history[0] = pm::nudge_sign(lfsr);
            plus += history[0] > 0 ? 1 : 0;
            const int signs[pm::NudgeStats::kLags] = {history[0], history[1], history[2], history[3]};
            const double px[2] = {-0.5 * history[1] + 0.1 * ((frame % 3) - 1), -0.5 * history[1]};
            stats.add(signs, px);
        }
        bool othersSmall = true;
        for (int l : {0, 2, 3})
            othersSmall = othersSmall && std::fabs(stats.mean(l, 0)) < 0.25;
        check(plus > 40 && plus < 80, "the nudge's signs: about as many of each");
        check(stats.best_lag() == 1 && close_to(stats.mean(1, 0), -0.5, 0.05) && close_to(stats.mean(1, 1), -0.5, 1e-9) &&
                  othersSmall,
              "the nudge statistics: the lag the game renders with (the others near 0), and how far it followed");
    }

    // The write log: TAA's history read, not a target rebound since.
    {
        pm::WriteLog log;
        int t0 = 0, t1 = 0;
        log.wrote(&t0, 10, 3, 0xAA);
        check(log.history(&t0, 11, 0xAA), "a target the same shader wrote a frame before: its history");
        check(!log.history(&t0, 11, 0xBB), "read by another shader: not its own history");
        check(!log.history(&t0, 10, 0xAA), "written this frame: not a history");
        log.wrote(&t0, 11, 0, 0);
        check(!log.history(&t0, 11, 0xAA), "bound for geometry since: not a history");
        check(!log.last(&t1).known, "a target never seen: no writer");
    }

    check(pm::velocity_like(34) && pm::velocity_like(36) && !pm::velocity_like(10), "RG16F / RG16_UINT motion-like, RGBA16F not");
    check(std::strcmp(pm::format_name(10), "RGBA16F") == 0, "format names");

    // A series' spread.
    {
        pm::Series s;
        for (int i = 0; i < 8; ++i)
            s.add(i % 2 ? 0.25 : -0.25);
        check(s.n == 8 && close_to(s.mean(), 0, 1e-12) && close_to(s.stddev(), 0.25, 1e-9) && s.distinct.size() == 2,
              "a series: mean, spread, distinct values");
    }
    return test_result();
}
