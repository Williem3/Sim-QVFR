// The sky eye fix's pure parts. A game's compute pass writes a map of view rays (texel (i, j) holds the ray
// O + i Dx + j Dy), and its sky reads that map at each eye's own screen UV. With one grid for both eyes and eyes that
// don't share one frustum (mirrored uneven fields of view, canted eyes), an eye reads the sky of another direction.
// Here: for each eye, the map UV that really holds the direction of each of its pixels (a projective map of its UV),
// how far that is from the eye's own UV, and what share of the eye lies past the grid's last rays. Checked offline
// (tests/multiview/sky_eye_logic.cpp). (recon: ace/four-views-sky-eye)
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace simqvfr::mv12 {

using SkyMat3 = std::array<std::array<double, 3>, 3>;

// The ray grid as its dispatch's constants and its map's size give it (rays in the game's own space).
struct SkyGrid {
    double origin[3] = {}, dx[3] = {}, dy[3] = {};
    uint32_t w = 0, h = 0;
};
// How an eye's vertex shader projects the sky's directions: four view rows (each row's x, y, z times the direction;
// the direction's w is 0) and the projection's x, y and w rows over the four view values.
struct SkyEyeProjection {
    double view[4][3] = {};
    double proj[3][4] = {};
};

// One eye's remap of its UV (u right, v down, 0..1 over the eye) into the map's: u' = (a u + b v + c) / (g u + h v + 1),
// v' = (d u + e v + f) / (g u + h v + 1), h = {a, b, c, d, e, f, g, h}. `identity`: the map already fits the eye (the
// game's read stands, bit for bit).
struct SkyRemap {
    bool ok = false;
    std::string why;
    bool identity = false;
    float h[8] = {1, 0, 0, 0, 1, 0, 0, 0};
    double shiftTexels = 0;     // the largest move over the eye, in map texels
    double clampedPercent = 0;  // the eye's share whose direction lies past the grid's first or last rays
    double behindPercent = 0;   // ... of which behind the grid's own plane (held at the edge)
};

// Shifts below this many map texels are the grid's own rounding: the eye's read is left as the game wrote it.
inline constexpr double kSkyIdentityTexels = 1.0 / 64;
// A remapped read's denominator held at or above this (a direction behind the grid's plane reads its edge, no flip).
inline constexpr float kSkyMinDenominator = 1.0f / 1024;
// The eye sampled kSkySamples x kSkySamples for the shift and the clamped share.
inline constexpr int kSkySamples = 64;

inline SkyMat3 sky_multiply(const SkyMat3& a, const SkyMat3& b) {
    SkyMat3 c{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) c[i][j] += a[i][k] * b[k][j];
    return c;
}
inline bool sky_inverse(const SkyMat3& m, SkyMat3& out) {
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                       m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    double scale = 0;
    for (const auto& r : m)
        for (double v : r) scale = std::max(scale, std::fabs(v));
    if (!std::isfinite(det) || scale == 0 || std::fabs(det) <= 1e-12 * scale * scale * scale) return false;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            const int a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, d = (i + 2) % 3;
            out[i][j] = (m[a][c] * m[b][d] - m[a][d] * m[b][c]) / det;
        }
    return true;
}
inline std::array<double, 3> sky_apply3(const SkyMat3& m, double x, double y, double z) {
    return {m[0][0] * x + m[0][1] * y + m[0][2] * z, m[1][0] * x + m[1][1] * y + m[1][2] * z,
            m[2][0] * x + m[2][1] * y + m[2][2] * z};
}
// A direction to the eye's clip x, y, w (the vertex shader's two matrices, the direction's w 0).
inline SkyMat3 sky_eye_matrix(const SkyEyeProjection& e) {
    SkyMat3 a{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            for (int k = 0; k < 4; ++k) a[r][c] += e.proj[r][k] * e.view[k][c];
    return a;
}
// The grid's (s, t, 1) in texels to its ray.
inline SkyMat3 sky_grid_matrix(const SkyGrid& g) {
    SkyMat3 m{};
    for (int r = 0; r < 3; ++r) m[r] = {g.dx[r], g.dy[r], g.origin[r]};
    return m;
}
// The eye's UV (v down) to its clip (x, y, 1): NDC = 2 u - 1, 1 - 2 v.
inline SkyMat3 sky_uv_to_clip() {
    return {{{2, 0, -1}, {0, -2, 1}, {0, 0, 1}}};
}
// The grid's texels (s, t, 1) to its map's UV: texel i's centre at (i + 0.5) / w.
inline SkyMat3 sky_texel_to_uv(const SkyGrid& g) {
    return {{{1.0 / g.w, 0, 0.5 / g.w}, {0, 1.0 / g.h, 0.5 / g.h}, {0, 0, 1}}};
}
// The map UV at an eye UV through h (the shader's own sums, the denominator held as it holds it).
inline void sky_apply(const float (&h)[8], double u, double v, double& mu, double& mv) {
    const double den = std::max<double>(h[6] * u + h[7] * v + 1.0, kSkyMinDenominator);
    mu = (h[0] * u + h[1] * v + h[2]) / den;
    mv = (h[3] * u + h[4] * v + h[5]) / den;
}

// Where each pixel of eye `e` finds its own direction in the grid's map.
inline SkyRemap sky_remap(const SkyGrid& g, const SkyEyeProjection& e) {
    SkyRemap r;
    if (!g.w || !g.h) return r.why = "the map's size isn't known", r;
    SkyMat3 gridInv, eyeInv;
    if (!sky_inverse(sky_grid_matrix(g), gridInv)) return r.why = "the grid's rays don't span a frustum", r;
    if (!sky_inverse(sky_eye_matrix(e), eyeInv)) return r.why = "the eye's projection can't be inverted", r;
    const SkyMat3 m = sky_multiply(sky_multiply(sky_texel_to_uv(g), gridInv), sky_multiply(eyeInv, sky_uv_to_clip()));
    if (!(m[2][2] > 0)) return r.why = "the eye's centre lies behind the grid's plane", r;
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<float>(m[i / 3][i % 3] / m[2][2]);
    for (const float v : r.h)
        if (!std::isfinite(v)) return r.why = "the remap isn't finite", r;
    int clamped = 0, behind = 0;
    const double lo[2] = {0.5 / g.w, 0.5 / g.h}, hi[2] = {1 - lo[0], 1 - lo[1]};
    for (int j = 0; j < kSkySamples; ++j)
        for (int i = 0; i < kSkySamples; ++i) {
            const double u = (i + 0.5) / kSkySamples, v = (j + 0.5) / kSkySamples;
            const auto q = sky_apply3(m, u, v, 1.0);
            if (!(q[2] > 0)) {
                ++behind, ++clamped;
                continue;
            }
            const double mu = q[0] / q[2], mv = q[1] / q[2];
            // (two-argument max in the list's order: the same value, no max_element call per sample)
            r.shiftTexels = std::max(std::max(r.shiftTexels, std::fabs(mu - u) * g.w), std::fabs(mv - v) * g.h);
            if (mu < lo[0] || mu > hi[0] || mv < lo[1] || mv > hi[1]) ++clamped;
        }
    const double n = kSkySamples * kSkySamples;
    r.clampedPercent = 100.0 * clamped / n;
    r.behindPercent = 100.0 * behind / n;
    r.identity = behind == 0 && r.shiftTexels < kSkyIdentityTexels;
    if (r.identity) {
        const float one[8] = {1, 0, 0, 0, 1, 0, 0, 0};
        std::copy(std::begin(one), std::end(one), r.h);
    }
    r.ok = true;
    return r;
}

// The last remaps made, kept by their exact inputs: a frame's measure, grids line, state log and rows ask for the same
// grid and eye several times, and sky_remap is pure (bitwise-equal inputs, the same remap). A miss makes it anew.
struct SkyRemapKeep {
    static constexpr int kKept = 12;  // (3 grid copies x 2 eyes, and the frame before's eyes for two)
    struct Entry {
        SkyGrid g;
        SkyEyeProjection e;
        SkyRemap r;
    };
    Entry kept[kKept];
    int n = 0, next = 0;
    uint64_t hits = 0, made = 0;
    SkyRemap get(const SkyGrid& g, const SkyEyeProjection& e) {
        for (int i = 0; i < n; ++i)
            if (std::memcmp(&kept[i].g, &g, sizeof(g)) == 0 && std::memcmp(&kept[i].e, &e, sizeof(e)) == 0) {
                ++hits;
                return kept[i].r;
            }
        Entry& at = kept[next];
        at.g = g, at.e = e, at.r = sky_remap(g, e);
        next = (next + 1) % kKept, n = n < kKept ? n + 1 : n;
        ++made;
        return at.r;
    }
};

// A direction's angles (degrees, x then y) in eye `frame`'s view: its view rows' x and y over z, z's sign taken from
// that eye's centre direction (a game's view may look down -z).
inline bool sky_angles(const SkyEyeProjection& frame, const std::array<double, 3>& d, double& ax, double& ay) {
    SkyMat3 inv;
    if (!sky_inverse(sky_eye_matrix(frame), inv)) return false;
    const auto c = sky_apply3(inv, 0, 0, 1);
    auto view = [&](const std::array<double, 3>& p, int row) {
        return frame.view[row][0] * p[0] + frame.view[row][1] * p[1] + frame.view[row][2] * p[2];
    };
    const double forward = view(c, 2) < 0 ? -1.0 : 1.0, z = view(d, 2) * forward;
    ax = std::atan2(view(d, 0), z) * 180.0 / 3.14159265358979323846;
    ay = std::atan2(view(d, 1), z) * 180.0 / 3.14159265358979323846;
    return true;
}
// The edges (left, right, top, bottom: degrees, the edge's own axis) of the grid and of each eye, in eye 0's view:
// the grid's at its outer texels' edges through its middle, an eye's at NDC -1 and +1 through its centre.
struct SkyEdges {
    bool ok = false;
    double grid[4] = {}, eye[2][4] = {};
};
inline SkyEdges sky_edges(const SkyGrid& g, const SkyEyeProjection (&eyes)[2]) {
    SkyEdges out;
    const SkyMat3 gm = sky_grid_matrix(g);
    const double mid[2] = {(g.w - 1) / 2.0, (g.h - 1) / 2.0};
    const double gridAt[4][2] = {{-0.5, mid[1]}, {g.w - 0.5, mid[1]}, {mid[0], -0.5}, {mid[0], g.h - 0.5}};
    const double ndcAt[4][2] = {{-1, 0}, {1, 0}, {0, 1}, {0, -1}};
    for (int k = 0; k < 4; ++k) {
        double ax = 0, ay = 0;
        if (!sky_angles(eyes[0], sky_apply3(gm, gridAt[k][0], gridAt[k][1], 1), ax, ay)) return out;
        out.grid[k] = k < 2 ? ax : ay;
    }
    for (int e = 0; e < 2; ++e) {
        SkyMat3 inv;
        if (!sky_inverse(sky_eye_matrix(eyes[e]), inv)) return out;
        for (int k = 0; k < 4; ++k) {
            double ax = 0, ay = 0;
            if (!sky_angles(eyes[0], sky_apply3(inv, ndcAt[k][0], ndcAt[k][1], 1), ax, ay)) return out;
            out.eye[e][k] = k < 2 ? ax : ay;
        }
    }
    out.ok = true;
    return out;
}

// One frame count's measurement as the line says it: the grid measured (its edges, each eye's shift and clamped share),
// or none (no grid read, or its map's size not known: the left eye's frustum taken, the eyes' edges only).
struct SkyMeasure {
    enum Kind : uint8_t { kGrid, kNoGrid, kNoSize };
    Kind kind = kNoGrid;
    SkyEdges edges;
    bool ok[2] = {true, true};
    double shift[2] = {}, clamped[2] = {};
    std::string why[2];
    uint32_t dispatches = 0, buffers = 0;
    bool gridEarlier = false;  // the grid from the frame count before the sky's
    int chosen = -1;           // the grid of rays (its dispatch's copy) whose map the sky reads; -1 not told by it
    int frames = 0;            // measurements in it (an average); 0: none yet
};
// An eye fits the grid within this many map texels (a corner origin's half texel, a projection's jitter).
inline constexpr double kSkyFitTexels = 0.75;
// The line's numbers are the mean of this many measurements (a temporal AA's jitter pattern: 8 frames), said again
// only on a change of its verdict or of more than kSkySayDegrees, kSkySayTexels or kSkySayPercent, at most once in
// kSkySayEveryMs.
inline constexpr int kSkyAverageFrames = 8;
inline constexpr double kSkySayDegrees = 0.1, kSkySayTexels = 0.1, kSkySayPercent = 0.1;
inline constexpr uint64_t kSkySayEveryMs = 1000;

// Whose grid it is, by the eyes' shifts against each other (one at most a quarter of the other's: that eye's), both
// within kSkyFitTexels (the grid fits both), else by the edges (one spanning both eyes: a centred one).
inline const char* sky_verdict_of(const SkyMeasure& m) {
    if (m.kind != SkyMeasure::kGrid) return "no grid measured";
    if (!m.ok[0] || !m.ok[1]) return "not known (a remap refused)";
    const double a = m.shift[0], b = m.shift[1];
    if (a < kSkyFitTexels && b < kSkyFitTexels) return "the grid fits each eye that reads it: nothing to remap";
    if (a <= b / 4) return "one grid for both eyes, it is the left eye's";
    if (b <= a / 4) return "one grid for both eyes, it is the right eye's";
    constexpr double kDegrees = 0.5;
    if (m.edges.ok) {
        const double left = std::min(m.edges.eye[0][0], m.edges.eye[1][0]),
                     right = std::max(m.edges.eye[0][1], m.edges.eye[1][1]);
        if (std::fabs(m.edges.grid[0] - left) < kDegrees && std::fabs(m.edges.grid[1] - right) < kDegrees)
            return "one grid for both eyes, it is the centre's (spanning both eyes)";
    }
    return "one grid for both eyes, it is neither eye's (another camera)";
}
// The same from both eyes' remaps and the edges.
inline const char* sky_verdict(const SkyRemap (&r)[2], const SkyEdges& edges) {
    SkyMeasure m;
    m.kind = SkyMeasure::kGrid;
    m.edges = edges;
    for (int e = 0; e < 2; ++e) m.ok[e] = r[e].ok, m.shift[e] = r[e].shiftTexels;
    return sky_verdict_of(m);
}

// The last kSkyAverageFrames measurements of one kind (a change of kind starts again).
struct SkyAverage {
    SkyMeasure ring[kSkyAverageFrames];
    int n = 0, at = 0;
    void add(const SkyMeasure& m) {
        if (n && ring[(at + kSkyAverageFrames - 1) % kSkyAverageFrames].kind != m.kind) n = 0;
        ring[at] = m;
        at = (at + 1) % kSkyAverageFrames;
        n = std::min(n + 1, kSkyAverageFrames);
    }
    bool full() const { return n == kSkyAverageFrames; }
    void restart() { n = 0; }
    SkyMeasure mean() const {
        SkyMeasure out = ring[(at + kSkyAverageFrames - 1) % kSkyAverageFrames];  // (the newest's kind and texts)
        out.frames = n;
        if (!n) return out;
        out.edges = SkyEdges{};
        out.edges.ok = true;
        for (int e = 0; e < 2; ++e) out.shift[e] = out.clamped[e] = 0;
        for (int k = 0; k < n; ++k) {
            const SkyMeasure& m = ring[(at + kSkyAverageFrames - 1 - k) % kSkyAverageFrames];
            out.edges.ok = out.edges.ok && m.edges.ok;
            for (int i = 0; i < 4; ++i) {
                out.edges.grid[i] += m.edges.grid[i] / n;
                for (int e = 0; e < 2; ++e) out.edges.eye[e][i] += m.edges.eye[e][i] / n;
            }
            for (int e = 0; e < 2; ++e) out.shift[e] += m.shift[e] / n, out.clamped[e] += m.clamped[e] / n;
        }
        return out;
    }
};
// The line's rule over a stream of measurements: a change seen restarts the average, and the line is said once a whole
// average has been made after it (never a mean of the old and the new), at most once in kSkySayEveryMs. True: say
// `out` (the mean) now.
struct SkyLine {
    SkyAverage average;
    SkyMeasure said;
    uint64_t saidMs = 0;
    bool fresh = false;  // a change seen: the next whole average is the one said
    bool add(const SkyMeasure& m, uint64_t ms, SkyMeasure& out);
};
inline bool sky_changed(const SkyMeasure& before, const SkyMeasure& now);
inline bool SkyLine::add(const SkyMeasure& m, uint64_t ms, SkyMeasure& out) {
    average.add(m);
    if (!average.full()) return false;
    const SkyMeasure mean = average.mean();
    if (!fresh) {
        if (!sky_changed(said, mean)) return false;
        fresh = true;
        average.restart();
        return false;
    }
    if (said.frames && ms < saidMs + kSkySayEveryMs) return false;
    fresh = false;
    said = mean, saidMs = ms, out = mean;
    return true;
}

// Whether `now` says something `said` didn't: another verdict or kind, other counts, or a number moved past its step.
inline bool sky_changed(const SkyMeasure& before, const SkyMeasure& now) {
    if (!before.frames) return true;
    if (before.kind != now.kind || std::string(sky_verdict_of(before)) != sky_verdict_of(now) ||
        before.dispatches != now.dispatches || before.buffers != now.buffers || before.gridEarlier != now.gridEarlier ||
        before.ok[0] != now.ok[0] || before.ok[1] != now.ok[1])
        return true;
    for (int i = 0; i < 4; ++i) {
        if (std::fabs(before.edges.grid[i] - now.edges.grid[i]) > kSkySayDegrees) return true;
        for (int e = 0; e < 2; ++e)
            if (std::fabs(before.edges.eye[e][i] - now.edges.eye[e][i]) > kSkySayDegrees) return true;
    }
    for (int e = 0; e < 2; ++e)
        if (std::fabs(before.shift[e] - now.shift[e]) > kSkySayTexels ||
            std::fabs(before.clamped[e] - now.clamped[e]) > kSkySayPercent)
            return true;
    return false;
}

}  // namespace simqvfr::mv12
