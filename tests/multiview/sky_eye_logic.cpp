// The sky eye fix's pure parts (engine/multiview/logic_sky_eye.h): a shared ray grid and both eyes' projections give
// each eye's remap, which must read every pixel's own direction within half a map texel wherever the grid holds it,
// be exactly the identity where the grid already fits the eye, and say whose grid it is. Headsets: the user's uneven
// mirrored fields of view, symmetric eyes, canted eyes, a centred grid, a grid per eye, a view looking down -z.
#include "multiview/sky_eye_logic.h"
#include "engine/multiview/logic_sky_eye.h"

namespace mv12test {

namespace {

constexpr double kPi = 3.14159265358979323846;
double rad(double degrees) {
    return degrees * kPi / 180.0;
}

// The direction of an eye's pixel at UV (u, v).
std::array<double, 3> direction(const mv::SkyEyeProjection& p, double u, double v) {
    mv::SkyMat3 inv;
    mv::sky_inverse(mv::sky_eye_matrix(p), inv);
    return mv::sky_apply3(inv, 2 * u - 1, 1 - 2 * v, 1);
}

// Over an eye's pixels (`n` x `n`, or a focus box of `box` x `box` of the eye's UV at `centre`): the largest error, in
// map texels, between where the read lands (remapped, or the game's own UV) and where the grid holds that pixel's
// direction, over the pixels whose direction the grid holds; and the share of pixels it doesn't hold.
struct Reads {
    double worst = 0;
    double outside = 0;
};
Reads reads(const mv::SkyGrid& g, const mv::SkyEyeProjection& eye, const float (*h)[8], double box = 1,
            const double (&centre)[2] = {0.5, 0.5}, int n = 97) {
    Reads out;
    mv::SkyMat3 gridInv;
    mv::sky_inverse(mv::sky_grid_matrix(g), gridInv);
    int outside = 0;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const double u = centre[0] + box * ((i + 0.5) / n - 0.5), v = centre[1] + box * ((j + 0.5) / n - 0.5);
            const auto d = direction(eye, u, v);
            const auto q = mv::sky_apply3(gridInv, d[0], d[1], d[2]);
            const double s = q[0] / q[2], t = q[1] / q[2];  // (the texel holding d)
            if (!(q[2] > 0) || s < 0 || t < 0 || s > g.w - 1.0 || t > g.h - 1.0) {
                ++outside;
                continue;
            }
            double mu = u, mvv = v;
            if (h) mv::sky_apply(*h, u, v, mu, mvv);
            out.worst = std::max({out.worst, std::fabs(mu * g.w - 0.5 - s), std::fabs(mvv * g.h - 0.5 - t)});
        }
    out.outside = 100.0 * outside / (n * n);
    return out;
}

struct Case {
    const char* name;
    SkyEyeSpec eye[2];
    mv::SkyGrid grid[2];  // the grid each eye reads (one grid: the same)
    bool identity[2];     // the remap each eye must get: none
    const char* verdict;  // the start of the verdict it must say
};

void sky_case(const Case& c, int& bad) {
    const mv::SkyEyeProjection eyes[2] = {sky_projection(c.eye[0]), sky_projection(c.eye[1])};
    mv::SkyRemap r[2];
    Reads on[2], off[2], focus[2];
    for (int e = 0; e < 2; ++e) {
        r[e] = mv::sky_remap(c.grid[e], eyes[e]);
        on[e] = reads(c.grid[e], eyes[e], &r[e].h);
        off[e] = reads(c.grid[e], eyes[e], nullptr);
        // (a focus view reads its eye's UV: an off-centre box of it, the gaze at the eye's outer side)
        const double centre[2] = {e ? 0.72 : 0.28, 0.4};
        focus[e] = reads(c.grid[e], eyes[e], &r[e].h, 0.35, centre);
    }
    const mv::SkyEdges edges = mv::sky_edges(c.grid[0], eyes);
    const std::string verdict = mv::sky_verdict(r, edges);
    bool ok = r[0].ok && r[1].ok && verdict.rfind(c.verdict, 0) == 0;
    for (int e = 0; e < 2; ++e) ok = ok && r[e].identity == c.identity[e] && on[e].worst < 0.5 && focus[e].worst < 0.5;
    std::printf(
        "d3d12 multiview gate sky eye %s: worst texels remapped left %.3f right %.3f (focus %.3f %.3f), the game's "
        "own %.3f %.3f; shift %.2f %.2f texels; identity %d %d; past the grid %.1f%% %.1f%% (by the eyes' pixels "
        "%.1f%% %.1f%%); edges grid %.2f %.2f %.2f %.2f, right eye %.2f %.2f %.2f %.2f; verdict \"%s\" -> %s\n",
        c.name, on[0].worst, on[1].worst, focus[0].worst, focus[1].worst, off[0].worst, off[1].worst, r[0].shiftTexels,
        r[1].shiftTexels, r[0].identity, r[1].identity, r[0].clampedPercent, r[1].clampedPercent, on[0].outside,
        on[1].outside, edges.grid[0], edges.grid[1], edges.grid[2], edges.grid[3], edges.eye[1][0], edges.eye[1][1],
        edges.eye[1][2], edges.eye[1][3], verdict.c_str(), ok ? "PASS" : "CHECK");
    if (!ok) ++bad;
    check(ok, c.name);
}

// sky_remap as it was before its per-sample max was written as two-argument maxes (the reference for the same results).
mv::SkyRemap sky_remap_before(const mv::SkyGrid& g, const mv::SkyEyeProjection& e) {
    mv::SkyRemap r;
    if (!g.w || !g.h) return r.why = "the map's size isn't known", r;
    mv::SkyMat3 gridInv, eyeInv;
    if (!mv::sky_inverse(mv::sky_grid_matrix(g), gridInv)) return r.why = "the grid's rays don't span a frustum", r;
    if (!mv::sky_inverse(mv::sky_eye_matrix(e), eyeInv)) return r.why = "the eye's projection can't be inverted", r;
    const mv::SkyMat3 m = mv::sky_multiply(mv::sky_multiply(mv::sky_texel_to_uv(g), gridInv),
                                           mv::sky_multiply(eyeInv, mv::sky_uv_to_clip()));
    if (!(m[2][2] > 0)) return r.why = "the eye's centre lies behind the grid's plane", r;
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<float>(m[i / 3][i % 3] / m[2][2]);
    for (const float v : r.h)
        if (!std::isfinite(v)) return r.why = "the remap isn't finite", r;
    int clamped = 0, behind = 0;
    const double lo[2] = {0.5 / g.w, 0.5 / g.h}, hi[2] = {1 - lo[0], 1 - lo[1]};
    for (int j = 0; j < mv::kSkySamples; ++j)
        for (int i = 0; i < mv::kSkySamples; ++i) {
            const double u = (i + 0.5) / mv::kSkySamples, v = (j + 0.5) / mv::kSkySamples;
            const auto q = mv::sky_apply3(m, u, v, 1.0);
            if (!(q[2] > 0)) {
                ++behind, ++clamped;
                continue;
            }
            const double mu = q[0] / q[2], mvv = q[1] / q[2];
            r.shiftTexels = std::max({r.shiftTexels, std::fabs(mu - u) * g.w, std::fabs(mvv - v) * g.h});
            if (mu < lo[0] || mu > hi[0] || mvv < lo[1] || mvv > hi[1]) ++clamped;
        }
    const double n = mv::kSkySamples * mv::kSkySamples;
    r.clampedPercent = 100.0 * clamped / n;
    r.behindPercent = 100.0 * behind / n;
    r.identity = behind == 0 && r.shiftTexels < mv::kSkyIdentityTexels;
    if (r.identity) {
        const float one[8] = {1, 0, 0, 0, 1, 0, 0, 0};
        std::copy(std::begin(one), std::end(one), r.h);
    }
    r.ok = true;
    return r;
}
// Every field, bit for bit.
bool same_remap(const mv::SkyRemap& a, const mv::SkyRemap& b) {
    return a.ok == b.ok && a.why == b.why && a.identity == b.identity && std::memcmp(a.h, b.h, sizeof(a.h)) == 0 &&
           std::memcmp(&a.shiftTexels, &b.shiftTexels, sizeof(double)) == 0 &&
           std::memcmp(&a.clampedPercent, &b.clampedPercent, sizeof(double)) == 0 &&
           std::memcmp(&a.behindPercent, &b.behindPercent, sizeof(double)) == 0;
}

// The remap's cheaper max and the kept remaps (SkyRemapKeep) give what sky_remap gave before, bit for bit, over the
// test headsets, random eyes and grids, and the refusals; a frame's asks (the measure, the grids line, the state log,
// the rows) are made once each. Offline timings beside them.
void sky_remap_same_checks(const SkyEyeSpec& left, const SkyEyeSpec& right, const mv::SkyGrid& gl) {
    std::vector<std::pair<mv::SkyGrid, mv::SkyEyeProjection>> in;
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    const auto rnd = [&](double a, double b) {  // (a fixed sequence: the same inputs every run)
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return a + (b - a) * static_cast<double>(seed >> 11) / 9007199254740992.0;
    };
    for (int k = 0; k < 200; ++k) {
        const SkyEyeSpec eye = sky_fov(rnd(30, 70), rnd(30, 70), rnd(30, 60), rnd(30, 60), rnd(-15, 15), k % 3 == 0);
        const SkyEyeSpec of =
            k % 4 == 0 ? eye : sky_fov(rnd(30, 70), rnd(30, 70), rnd(30, 60), rnd(30, 60), rnd(-15, 15), k % 3 == 0);
        const uint32_t w = 16 + static_cast<uint32_t>(rnd(0, 400)), h = 16 + static_cast<uint32_t>(rnd(0, 300));
        in.push_back({sky_grid_for(of, w, h, rnd(0.1, 10)), sky_projection(eye)});
    }
    in.push_back({gl, sky_projection(left)}), in.push_back({gl, sky_projection(right)});
    mv::SkyGrid flat = gl, empty = gl, behind = gl;
    for (int c = 0; c < 3; ++c) flat.dy[c] = flat.dx[c], behind.origin[c] = -behind.origin[c];
    empty.w = 0;
    in.push_back({flat, sky_projection(right)}), in.push_back({empty, sky_projection(right)});
    in.push_back({behind, sky_projection(right)});
    int differ = 0, refused = 0;
    for (const auto& [g, e] : in) {
        const mv::SkyRemap a = mv::sky_remap(g, e), b = sky_remap_before(g, e);
        differ += same_remap(a, b) ? 0 : 1, refused += a.ok ? 0 : 1;
    }
    std::printf("d3d12 multiview gate sky eye remap same: inputs %zu (refused %d), differing fields %d -> %s\n",
                in.size(), refused, differ, differ == 0 && refused >= 2 ? "PASS" : "CHECK");
    check(differ == 0 && refused >= 2, "sky eye: the remap's cheaper max gives the same remap, bit for bit");
    // (a frame's asks as sky_eye_frame makes them: the measure's two, the grids line's three copies x two eyes, the
    // state log's and the own map's copy_eye pairs, the rows' two; then the next frame's eyes moved)
    mv::SkyRemapKeep keep;
    int keptDiffer = 0, asks = 0;
    const mv::SkyGrid copies[3] = {in[1].first, in[2].first, in[3].first};
    for (int frame = 0; frame < 4; ++frame) {
        mv::SkyEyeProjection eyes[2] = {in[10 + frame].second, in[20 + frame].second};
        const int order[][2] = {{0, 0}, {0, 1}, {0, 0}, {0, 1}, {1, 0}, {1, 1}, {2, 0}, {2, 1},
                                {0, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 0}, {0, 1}, {0, 0}, {0, 1}};
        for (const auto& [c, e] : order) {
            keptDiffer += same_remap(keep.get(copies[c], eyes[e]), sky_remap_before(copies[c], eyes[e])) ? 0 : 1;
            ++asks;
        }
    }
    const bool keptOk = keptDiffer == 0 && keep.made == 4 * 6 && keep.hits == static_cast<uint64_t>(asks) - 4 * 6;
    std::printf("d3d12 multiview gate sky eye remap kept: asks %d, made %llu, kept %llu, differing %d -> %s\n", asks,
                static_cast<unsigned long long>(keep.made), static_cast<unsigned long long>(keep.hits), keptDiffer,
                keptOk ? "PASS" : "CHECK");
    // Control: an eye one bit off isn't taken for the kept one (made anew), and the other eye's kept remap handed
    // for this eye is caught as different.
    mv::SkyEyeProjection off = in[23].second;
    uint64_t bits;
    std::memcpy(&bits, &off.proj[0][0], sizeof(bits)), ++bits, std::memcpy(&off.proj[0][0], &bits, sizeof(bits));
    const uint64_t madeBefore = keep.made;
    (void)keep.get(copies[0], off);
    const bool missed = keep.made == madeBefore + 1 &&
                        !same_remap(keep.get(copies[0], in[13].second), sky_remap_before(copies[0], in[23].second));
    std::printf(
        "d3d12 multiview gate sky eye remap kept control: an eye one bit off made anew %d, the other eye's remap "
        "handed -> %s\n",
        static_cast<int>(keep.made - madeBefore), missed ? "FAIL as it must" : "CHECK");
    check(keptOk && missed, "sky eye: the kept remaps are sky_remap's, made once a frame each");
    // (offline timing: one remap before and now, and a frame's 16 asks before and kept)
    const auto us = [](auto&& fn, int n) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i) fn(i);
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / n;
    };
    volatile double sink = 0;
    const double before =
        us([&](int i) { sink = sink + sky_remap_before(in[i % 200].first, in[i % 200].second).shiftTexels; }, 400);
    const double now =
        us([&](int i) { sink = sink + mv::sky_remap(in[i % 200].first, in[i % 200].second).shiftTexels; }, 400);
    mv::SkyRemapKeep timedKeep;
    const double frameBefore = us(
        [&](int i) {
            for (int a = 0; a < 16; ++a)
                sink = sink + sky_remap_before(copies[a % 3], in[(i + a % 2) % 200].second).shiftTexels;
        },
        50);
    const double frameKept = us(
        [&](int i) {
            for (int a = 0; a < 16; ++a)
                sink = sink + timedKeep.get(copies[a % 3], in[(i + a % 2) % 200].second).shiftTexels;
        },
        50);
    std::printf(
        "     sky eye remap offline timing: one remap %.1f us before, %.1f us now; a frame's 16 asks (6 distinct) "
        "%.1f us before, %.1f us kept\n",
        before, now, frameBefore, frameKept);
}

}  // namespace

// An eye: its tangents (left, right, up, down, signed: left and down negative), its yaw (canting, degrees) and whether
// its view looks down -z (a right-handed game).
SkyEyeSpec sky_fov(double leftDeg, double rightDeg, double upDeg, double downDeg, double yaw, bool minusZ) {
    return {
        -std::tan(rad(leftDeg)), std::tan(rad(rightDeg)), std::tan(rad(upDeg)), -std::tan(rad(downDeg)), yaw, minusZ};
}
// The eye's view rows (world to view, a yaw about y) and its off-axis projection, as a game's vertex shader holds them.
mv::SkyEyeProjection sky_projection(const SkyEyeSpec& e) {
    mv::SkyEyeProjection p;
    const double c = std::cos(rad(e.yaw)), s = std::sin(rad(e.yaw)), z = e.minusZ ? -1.0 : 1.0;
    const double rows[3][3] = {{c, 0, -s}, {0, 1, 0}, {z * s, 0, z * c}};
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) p.view[r][k] = rows[r][k];
    const double w = e.right - e.left, h = e.up - e.down;
    // (clip x = 2 x / w - (r + l) / w * depth, depth = z or -z; clip w = depth)
    p.proj[0][0] = 2 / w, p.proj[0][2] = -(e.right + e.left) / w * z;
    p.proj[1][1] = 2 / h, p.proj[1][2] = -(e.up + e.down) / h * z;
    p.proj[2][2] = z;
    return p;
}
// The grid a game would make for `spec`: texel (i, j) holds the direction at its centre's UV, rays scaled by `k`.
mv::SkyGrid sky_grid_for(const SkyEyeSpec& spec, uint32_t w, uint32_t h, double k) {
    const mv::SkyEyeProjection p = sky_projection(spec);
    mv::SkyGrid g;
    g.w = w, g.h = h;
    const auto at0 = direction(p, 0.5 / w, 0.5 / h), atX = direction(p, 1.5 / w, 0.5 / h),
               atY = direction(p, 0.5 / w, 1.5 / h);
    for (int c = 0; c < 3; ++c) {
        g.origin[c] = k * at0[c];
        g.dx[c] = k * (atX[c] - at0[c]);
        g.dy[c] = k * (atY[c] - at0[c]);
    }
    return g;
}

void sky_eye_logic_checks() {
    // The user's headset: left eye -55.08 / +45.54, right eye mirrored, up and down 44.55; a 163 x 131 grid.
    const SkyEyeSpec left = sky_fov(55.08, 45.54, 44.55, 44.55), right = sky_fov(45.54, 55.08, 44.55, 44.55);
    const SkyEyeSpec sym = sky_fov(50.31, 50.31, 44.55, 44.55);
    const SkyEyeSpec cantL = sky_fov(55.08, 45.54, 44.55, 44.55, -5), cantR = sky_fov(45.54, 55.08, 44.55, 44.55, 5);
    const SkyEyeSpec centre = sky_fov(55.08, 55.08, 44.55, 44.55);
    const SkyEyeSpec leftZ = sky_fov(55.08, 45.54, 44.55, 44.55, 0, true),
                     rightZ = sky_fov(45.54, 55.08, 44.55, 44.55, 0, true);
    const uint32_t w = 163, h = 131;
    const mv::SkyGrid gl = sky_grid_for(left, w, h, 3.7);
    const Case cases[] = {
        {"uneven, the left eye's grid",
         {left, right},
         {gl, gl},
         {true, false},
         "one grid for both eyes, it is the left"},
        {"symmetric eyes",
         {sym, sym},
         {sky_grid_for(sym, w, h), sky_grid_for(sym, w, h)},
         {true, true},
         "the grid fits each eye"},
        {"canted eyes",
         {cantL, cantR},
         {sky_grid_for(cantL, w, h), sky_grid_for(cantL, w, h)},
         {true, false},
         "one grid for both eyes, it is the left"},
        {"a centred grid",
         {left, right},
         {sky_grid_for(centre, 2 * w, h), sky_grid_for(centre, 2 * w, h)},
         {false, false},
         "one grid for both eyes, it is the centre"},
        {"a grid per eye", {left, right}, {gl, sky_grid_for(right, w, h)}, {true, true}, "the grid fits each eye"},
        {"a view down -z",
         {leftZ, rightZ},
         {sky_grid_for(leftZ, w, h), sky_grid_for(leftZ, w, h)},
         {true, false},
         "one grid for both eyes, it is the left"},
    };
    int bad = 0;
    for (const Case& c : cases) sky_case(c, bad);
    // The user's headset in numbers: the right eye's outer ~17% past the left eye's grid, the edges as measured.
    {
        const mv::SkyEyeProjection eyes[2] = {sky_projection(left), sky_projection(right)};
        const mv::SkyRemap r = mv::sky_remap(gl, eyes[1]);
        const mv::SkyEdges e = mv::sky_edges(gl, eyes);
        const bool ok = r.ok && std::fabs(r.clampedPercent - 16.9) < 1.0 && r.behindPercent == 0 && e.ok &&
                        std::fabs(e.eye[1][0] + 45.54) < 0.05 && std::fabs(e.eye[1][1] - 55.08) < 0.05 &&
                        std::fabs(e.grid[0] + 55.08) < 0.3 && std::fabs(e.grid[1] - 45.54) < 0.3;
        std::printf(
            "d3d12 multiview gate sky eye numbers: the right eye past the left eye's grid %.1f%% (behind %.1f%%), its "
            "edges %.2f %.2f, the grid's %.2f %.2f -> %s\n",
            r.clampedPercent, r.behindPercent, e.eye[1][0], e.eye[1][1], e.grid[0], e.grid[1], ok ? "PASS" : "CHECK");
        check(ok, "sky eye: the user's headset: the clamped share and the edges");
    }
    // Control: the game's own read (no remap) of the uneven case misses the right eye's direction by many texels.
    {
        const mv::SkyEyeProjection eye = sky_projection(right);
        const Reads off = reads(gl, eye, nullptr);
        const bool fails = off.worst > 0.5;
        std::printf(
            "d3d12 multiview gate sky eye control: the right eye's own UV on the left eye's grid, worst %.2f "
            "texels -> %s\n",
            off.worst, fails ? "FAIL as it must" : "CHECK");
        check(fails, "sky eye control: without the remap the right eye reads another direction");
    }
    // A degenerate grid and a map of no size are refused with a reason (the game's read stands).
    {
        mv::SkyGrid flat = gl;
        for (int c = 0; c < 3; ++c) flat.dy[c] = flat.dx[c];
        mv::SkyGrid empty = gl;
        empty.w = 0;
        const mv::SkyRemap a = mv::sky_remap(flat, sky_projection(right)),
                           b = mv::sky_remap(empty, sky_projection(right));
        const bool ok = !a.ok && !a.why.empty() && !b.ok && !b.why.empty();
        std::printf("d3d12 multiview gate sky eye refusals: flat grid \"%s\", no size \"%s\" -> %s\n", a.why.c_str(),
                    b.why.c_str(), ok ? "PASS" : "CHECK");
        check(ok, "sky eye: a grid that spans no frustum, or a map of no size, refused");
    }
    // A grid whose origin is a texel's corner (half a texel off the left eye's centres): still the left eye's.
    {
        mv::SkyGrid corner = gl;
        for (int c = 0; c < 3; ++c) corner.origin[c] -= 0.5 * (corner.dx[c] + corner.dy[c]);
        const mv::SkyEyeProjection eyes[2] = {sky_projection(left), sky_projection(right)};
        const mv::SkyRemap r[2] = {mv::sky_remap(corner, eyes[0]), mv::sky_remap(corner, eyes[1])};
        const std::string v = mv::sky_verdict(r, mv::sky_edges(corner, eyes));
        const bool ok = v.rfind("one grid for both eyes, it is the left eye's", 0) == 0 && r[0].shiftTexels > 0.4;
        std::printf("d3d12 multiview gate sky eye corner origin: shifts %.2f %.2f, verdict \"%s\" -> %s\n",
                    r[0].shiftTexels, r[1].shiftTexels, v.c_str(), ok ? "PASS" : "CHECK");
        check(ok, "sky eye: a grid half a texel off the left eye's is still the left eye's");
    }
    // The line's average: an 8-frame jitter of the eyes' edges and shifts (+-0.05 degrees, +-0.04 texels) says
    // nothing new; a move of 0.2 degrees does (the control).
    {
        mv::SkyMeasure base;
        base.kind = mv::SkyMeasure::kGrid;
        base.edges.ok = true;
        const double edges[4] = {-55.08, 45.54, 44.55, -44.55};
        for (int i = 0; i < 4; ++i) base.edges.grid[i] = base.edges.eye[0][i] = base.edges.eye[1][i] = edges[i];
        base.shift[1] = 27.49, base.clamped[1] = 17.2;
        mv::SkyLine line;
        int sayings = 0;
        uint64_t ms = 0;
        for (int f = 0; f < 64; ++f, ms += 11) {  // (90 frames a second)
            mv::SkyMeasure m = base, out;
            const double j = ((f % 8) - 3.5) / 3.5;  // (-1..1 over the pattern)
            for (int i = 0; i < 4; ++i) m.edges.eye[1][i] += 0.05 * j;
            m.shift[1] += 0.04 * j;
            sayings += line.add(m, ms, out) ? 1 : 0;
        }
        mv::SkyMeasure moved = base, out;
        moved.edges.eye[1][1] += 0.2;
        int movedSayings = 0;
        for (int f = 0; f < 200; ++f, ms += 11) movedSayings += line.add(moved, ms, out) ? 1 : 0;
        const bool movedSaid = movedSayings == 1 && std::fabs(out.edges.eye[1][1] - (45.54 + 0.2)) < 1e-9 + 0.001;
        std::printf("d3d12 multiview gate sky eye line quiet: 64 jittered frames said %d time(s) -> %s\n", sayings,
                    sayings == 1 ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate sky eye line quiet control: a 0.2 degree move said %d time(s) -> %s\n",
                    movedSayings, movedSaid ? "FAIL as it must" : "CHECK");
        check(sayings == 1 && movedSaid, "sky eye: the line quiet under jitter, said on a real change");
    }
    sky_remap_same_checks(cases[0].eye[0], cases[0].eye[1], gl);
    std::printf("d3d12 multiview gate sky eye logic: cases %zu, wrong %d -> %s\n", std::size(cases), bad,
                bad ? "CHECK" : "PASS");
}

}  // namespace mv12test
