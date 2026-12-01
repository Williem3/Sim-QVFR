#include "dlss_probe_math.h"

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "../../engine/dlss_math.h"

namespace scs::probe_math {

namespace {

using M4 = double[4][4];

double dot3(const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

bool finite16(const float* m, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(m[i]))
            return false;
    return true;
}

double max_abs(const M4& m) {
    double v = 0;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            v = std::max(v, std::fabs(m[r][c]));
    return v;
}

void read4(const float* m16, bool rows, M4& out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r][c] = rows ? m16[r * 4 + c] : m16[c * 4 + r];
}

// Tangents from an axis's NDC = slope * tangent + centre.
void tangents(double slope, double centre, double& lo, double& hi) {
    lo = (-1 - centre) / slope;
    hi = (1 - centre) / slope;
}

bool plausible_fov(const Shape& s) {
    const double w = s.tan[1] - s.tan[0], h = s.tan[3] - s.tan[2];
    return w > 0.05 && w < 50 && h > 0.05 && h < 50 && std::fabs(s.centre[0]) < 2 && std::fabs(s.centre[1]) < 2;
}

bool depth_of(double a, double b, Shape& s) {
    double nearM = 0, farM = 0;
    bool infinite = false;
    if (!std::isfinite(a) || !std::isfinite(b) || !simqvfr::dlss::near_far(a, b, nearM, farM, infinite))
        return false;
    s.depthA = a;
    s.depthB = b;
    s.nearM = nearM;
    s.farM = farM;
    s.infinite = infinite;
    s.depth = true;
    return true;
}

// x = a.x + c.z, y = b.y + d.z, z = e.z + f, w = +-z (any scale).
bool try_projection(const M4& m, Shape& out) {
    const double big = max_abs(m);
    if (!(big > 0))
        return false;
    const double eps = 1e-6 * big;
    const auto zero = [&](double v) { return std::fabs(v) <= eps; };
    if (!zero(m[3][0]) || !zero(m[3][1]) || !zero(m[3][3]) || zero(m[3][2]))
        return false;
    if (!zero(m[0][1]) || !zero(m[0][3]) || zero(m[0][0]) || !zero(m[1][0]) || !zero(m[1][3]) || zero(m[1][1]) ||
        !zero(m[2][0]) || !zero(m[2][1]))
        return false;
    const double s = std::fabs(m[3][2]), sign = m[3][2] > 0 ? 1 : -1;
    Shape r;
    r.kind = Kind::projection;
    r.scale = s;
    r.centre[0] = m[0][2] / s * sign;
    r.centre[1] = m[1][2] / s * sign;
    tangents(std::fabs(m[0][0]) / s, r.centre[0], r.tan[0], r.tan[1]);
    tangents(std::fabs(m[1][1]) / s, r.centre[1], r.tan[2], r.tan[3]);
    if (!plausible_fov(r))
        return false;
    depth_of(m[2][2] / s * sign, m[2][3] / s, r);
    r.haveCamera = true;  // its input is the view's space: the camera at the origin
    out = r;
    return true;
}

bool solve3(const double (&a)[3][3], const double (&b)[3], double (&x)[3]) {
    const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                       a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (!(std::fabs(det) > 1e-18) || !std::isfinite(det))
        return false;
    for (int k = 0; k < 3; ++k) {
        double t[3][3];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                t[r][c] = c == k ? b[r] : a[r][c];
        x[k] = (t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) - t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0]) +
                t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0])) /
               det;
    }
    return true;
}

// A projection times an angle-keeping transform: the w row's direction is the forward axis, the x and y rows less their
// forward parts are perpendicular, the z row is the w row scaled (plus a constant): depth = A + B / w.
bool try_clip(const M4& m, Shape& out) {
    const double W[3] = {m[3][0], m[3][1], m[3][2]};
    const double nW = std::sqrt(dot3(W, W));
    const double big = max_abs(m);
    if (!(nW > 1e-9 * big) || !(big > 0))
        return false;
    const double f[3] = {W[0] / nW, W[1] / nW, W[2] / nW};
    double axis[2][3], beta[2], alpha[2];
    for (int k = 0; k < 2; ++k) {
        const double X[3] = {m[k][0], m[k][1], m[k][2]};
        alpha[k] = dot3(X, f);
        for (int i = 0; i < 3; ++i)
            axis[k][i] = X[i] - alpha[k] * f[i];
        beta[k] = std::sqrt(dot3(axis[k], axis[k]));
        if (!(beta[k] > 1e-6 * nW))
            return false;
        for (double& v : axis[k])
            v /= beta[k];
    }
    if (std::fabs(dot3(axis[0], axis[1])) > 1e-3)
        return false;  // the screen's axes aren't perpendicular in the input: not a camera (or a world part that shears)
    const double Z[3] = {m[2][0], m[2][1], m[2][2]};
    const double sz = dot3(Z, W) / (nW * nW);
    double residual = 0;
    for (int i = 0; i < 3; ++i)
        residual += (Z[i] - sz * W[i]) * (Z[i] - sz * W[i]);
    if (!(residual <= 1e-6 * dot3(Z, Z) + 1e-12 * nW * nW))
        return false;
    Shape r;
    r.kind = Kind::clip;
    r.scale = nW;
    for (int k = 0; k < 2; ++k) {
        r.centre[k] = alpha[k] / nW;
        tangents(beta[k] / nW, r.centre[k], r.tan[2 * k], r.tan[2 * k + 1]);
    }
    if (!plausible_fov(r))
        return false;
    if (!depth_of(sz, m[2][3] - sz * m[3][3], r) || r.nearM > 50)
        return false;
    const double a[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[3][0], m[3][1], m[3][2]}};
    const double b[3] = {-m[0][3], -m[1][3], -m[3][3]};
    r.haveCamera = solve3(a, b, r.camera);
    out = r;
    return true;
}

// R (3x3, by rows) a turn times one scale: its kind, scale and handedness. False: not one.
bool turn_and_scale(const double (&R)[3][3], double& scale, bool& mirrored) {
    double g[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            g[i][j] = R[i][0] * R[j][0] + R[i][1] * R[j][1] + R[i][2] * R[j][2];
    const double s2 = (g[0][0] + g[1][1] + g[2][2]) / 3;
    if (!(s2 > 1e-12) || !std::isfinite(s2))
        return false;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            if (std::fabs(g[i][j] - (i == j ? s2 : 0)) > 1e-3 * s2)
                return false;
    const double det = R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) - R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
                       R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    scale = std::sqrt(s2);
    mirrored = det < 0;
    return true;
}

// [R | t] by rows (x, y, z rows with the move in .w): kind, scale, the inverse's origin (a view's camera).
bool affine_rows(const double (&R)[3][3], const double (&t)[3], Shape& out) {
    double scale = 1;
    bool mirrored = false;
    if (!turn_and_scale(R, scale, mirrored))
        return false;
    // Not an all-but-identity block of plain numbers (the unit rows (1,0,0,0) ... say nothing as a camera): a turn
    // without a move or a scale is kept, but counts as rigid only with a move or a turn in it.
    Shape r;
    r.kind = std::fabs(scale - 1) < 2e-3 ? Kind::rigid : Kind::similarity;
    r.scale = scale;
    r.mirrored = mirrored;
    // The inverse's origin: -R^-1 t = -R^T t / s^2.
    for (int i = 0; i < 3; ++i)
        r.camera[i] = -(R[0][i] * t[0] + R[1][i] * t[1] + R[2][i] * t[2]) / (scale * scale);
    r.haveCamera = true;
    out = r;
    return true;
}

bool try_rigid4(const M4& m, Shape& out) {
    const double eps = 1e-6 * std::max(1.0, max_abs(m));
    if (std::fabs(m[3][0]) > eps || std::fabs(m[3][1]) > eps || std::fabs(m[3][2]) > eps || std::fabs(m[3][3] - 1) > 1e-5)
        return false;
    const double R[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[2][0], m[2][1], m[2][2]}};
    const double t[3] = {m[0][3], m[1][3], m[2][3]};
    return affine_rows(R, t, out);
}

}  // namespace

const char* kind_name(Kind kind) {
    switch (kind) {
        case Kind::rigid: return "rigid";
        case Kind::similarity: return "similarity";
        case Kind::projection: return "projection";
        case Kind::clip: return "clip";
        default: return "none";
    }
}

Shape classify(const float* m16) {
    if (!m16 || !finite16(m16, 16))
        return {};
    M4 m;
    for (const bool rows : {true, false}) {
        read4(m16, rows, m);
        Shape s;
        if (try_projection(m, s)) {
            s.rows = rows;
            return s;
        }
    }
    for (const bool rows : {true, false}) {
        read4(m16, rows, m);
        Shape s;
        if (try_clip(m, s)) {
            s.rows = rows;
            return s;
        }
    }
    for (const bool rows : {true, false}) {
        read4(m16, rows, m);
        Shape s;
        if (try_rigid4(m, s)) {
            s.rows = rows;
            return s;
        }
    }
    return {};
}

Shape classify3x4(const float* m12) {
    if (!m12 || !finite16(m12, 12))
        return {};
    const double R[3][3] = {{m12[0], m12[1], m12[2]}, {m12[4], m12[5], m12[6]}, {m12[8], m12[9], m12[10]}};
    const double t[3] = {m12[3], m12[7], m12[11]};
    Shape s;
    if (!affine_rows(R, t, s))
        return {};
    s.rowCount = 3;
    return s;
}

std::string describe(const Shape& s) {
    char buf[320];
    const char* how = s.rows ? "by rows" : "by columns";
    switch (s.kind) {
        case Kind::projection:
        case Kind::clip: {
            char depth[96] = "depth not plausible";
            if (s.depth)
                std::snprintf(depth, sizeof(depth), "depth %.3f..%s%.0f m (%s)", s.nearM, s.infinite ? "past " : "",
                              s.farM, s.depthB > 0 ? "reversed" : "0 near");
            char camera[96] = "";
            if (s.kind == Kind::clip && s.haveCamera)
                std::snprintf(camera, sizeof(camera), ", camera %.3f,%.3f,%.3f, w-row length %.4g", s.camera[0],
                              s.camera[1], s.camera[2], s.scale);
            std::snprintf(buf, sizeof(buf), "%s %s: tan %.4f/%.4f/%.4f/%.4f, centre %.6f,%.6f, %s%s", kind_name(s.kind),
                          how, s.tan[0], s.tan[1], s.tan[2], s.tan[3], s.centre[0], s.centre[1], depth, camera);
            break;
        }
        case Kind::rigid:
        case Kind::similarity:
            std::snprintf(buf, sizeof(buf), "%s %s%s%s, scale %.4g, inverse's origin %.3f,%.3f,%.3f", kind_name(s.kind),
                          s.rowCount == 3 ? "3x4 " : "", how, s.mirrored ? " (mirrored)" : "", s.scale, s.camera[0],
                          s.camera[1], s.camera[2]);
            break;
        default: std::snprintf(buf, sizeof(buf), "none"); break;
    }
    return buf;
}

FovMatch compare_fov(const double (&shape)[4], const float (&located)[4], double tol) {
    FovMatch best;
    best.worst = 1e30;
    for (int flip = 0; flip < 4; ++flip) {
        double t[4] = {shape[0], shape[1], shape[2], shape[3]};
        if (flip & 1) {
            t[0] = -shape[1];
            t[1] = -shape[0];
        }
        if (flip & 2) {
            t[2] = -shape[3];
            t[3] = -shape[2];
        }
        double worst = 0;
        for (int i = 0; i < 4; ++i)
            worst = std::max(worst, std::fabs(t[i] - located[i]));
        if (worst < best.worst) {
            best.worst = worst;
            best.mirrored = flip != 0;
        }
    }
    best.match = best.worst <= tol;
    return best;
}

void located_centre(const float (&f)[4], double (&centre)[2]) {
    const double w = static_cast<double>(f[1]) - f[0], h = static_cast<double>(f[3]) - f[2];
    centre[0] = w > 0 ? -(static_cast<double>(f[1]) + f[0]) / w : 0;
    centre[1] = h > 0 ? -(static_cast<double>(f[3]) + f[2]) / h : 0;
}

std::vector<Hit> scan_rows(const float* data, size_t rows) {
    std::vector<Hit> hits;
    if (!data)
        return hits;
    size_t r = 0;
    while (r + 3 <= rows) {
        if (r + 4 <= rows) {
            const Shape s = classify(data + r * 4);
            if (s.kind != Kind::none) {
                hits.push_back({static_cast<int>(r), s});
                r += 4;
                continue;
            }
        }
        const Shape s3 = classify3x4(data + r * 4);
        if (s3.kind != Kind::none) {
            hits.push_back({static_cast<int>(r), s3});
            r += 3;
            continue;
        }
        ++r;
    }
    return hits;
}

bool centre_offset_px(const std::vector<Hit>& hits, const float (&located)[4], unsigned width, unsigned height,
                      double (&px)[2], const Shape** used) {
    for (const Hit& h : hits) {
        if (h.shape.kind != Kind::clip && h.shape.kind != Kind::projection)
            continue;
        double expected[2];
        located_centre(located, expected);
        const FovMatch m = compare_fov(h.shape.tan, located, 0.05);
        // A mirrored reading has its axis the other way: so is its centre.
        double tanMirror[4] = {-h.shape.tan[1], -h.shape.tan[0], h.shape.tan[2], h.shape.tan[3]};
        const bool flipX = m.mirrored && compare_fov(tanMirror, located, m.worst + 1e-12).worst <= m.worst + 1e-12;
        const double cx = flipX ? -h.shape.centre[0] : h.shape.centre[0];
        px[0] = (cx - expected[0]) * width / 2.0;
        px[1] = (h.shape.centre[1] - expected[1]) * height / 2.0;
        if (used)
            *used = &h.shape;
        return true;
    }
    return false;
}

void Series::add(double v) {
    if (!std::isfinite(v))
        return;
    lo = n ? std::min(lo, v) : v;
    hi = n ? std::max(hi, v) : v;
    ++n;
    sum += v;
    sum2 += v * v;
    const double q = std::round(v * 1000) / 1000;
    if (distinct.size() < 33 && std::find(distinct.begin(), distinct.end(), q) == distinct.end())
        distinct.push_back(q);
}

double Series::stddev() const {
    if (n < 2)
        return 0;
    const double m = mean();
    return std::sqrt(std::max(0.0, sum2 / static_cast<double>(n) - m * m));
}

std::string Series::line(const char* unit) const {
    if (!n)
        return "no samples";
    char buf[200];
    std::snprintf(buf, sizeof(buf), "n %llu mean %.4f sd %.4f range %.4f..%.4f %s, %zu%s distinct",
                  static_cast<unsigned long long>(n), mean(), stddev(), lo, hi, unit,
                  std::min<size_t>(distinct.size(), 32), distinct.size() > 32 ? "+" : "");
    return buf;
}

int nudge_sign(uint32_t& state) {
    if (!(state & 0xffff))
        state = 0xACE1u;
    const uint32_t bit = state & 1;
    state = (state & 0xffff) >> 1;
    if (bit)
        state ^= 0xB400u;
    return bit ? 1 : -1;
}

void NudgeStats::add(const int (&signs)[kLags], const double (&px)[2]) {
    for (int l = 0; l < kLags; ++l) {
        if (!signs[l])
            continue;
        sum[l][0] += signs[l] * px[0];
        sum[l][1] += signs[l] * px[1];
        ++n[l];
    }
}

int NudgeStats::best_lag() const {
    int best = -1;
    double size = -1;
    for (int l = 0; l < kLags; ++l)
        if (n[l] && std::fabs(mean(l, 0)) > size) {
            size = std::fabs(mean(l, 0));
            best = l;
        }
    return best;
}

void WriteLog::wrote(const void* texture, uint64_t frame, uint64_t draw, uint64_t ps) {
    if (!texture)
        return;
    for (Entry& e : entries_)
        if (e.texture == texture) {
            e.w = {frame, draw, ps, true};
            return;
        }
    if (entries_.size() >= 256)
        entries_.erase(entries_.begin());
    entries_.push_back({texture, {frame, draw, ps, true}});
}

Writer WriteLog::last(const void* texture) const {
    for (const Entry& e : entries_)
        if (e.texture == texture)
            return e.w;
    return {};
}

bool WriteLog::history(const void* texture, uint64_t frame, uint64_t ps) const {
    const Writer w = last(texture);
    return w.known && w.ps == ps && w.frame < frame;
}

const char* format_name(int f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return "RGBA32F";
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "RGBA16_TYPELESS";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
        case DXGI_FORMAT_R16G16B16A16_UNORM: return "RGBA16_UNORM";
        case DXGI_FORMAT_R16G16B16A16_UINT: return "RGBA16_UINT";
        case DXGI_FORMAT_R16G16B16A16_SNORM: return "RGBA16_SNORM";
        case DXGI_FORMAT_R32G32_TYPELESS: return "RG32_TYPELESS";
        case DXGI_FORMAT_R32G32_FLOAT: return "RG32F";
        case DXGI_FORMAT_R32G32_UINT: return "RG32_UINT";
        case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32S8";
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32F_X8X24";
        case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2";
        case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "RGBA8_TYPELESS";
        case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "RGBA8_SRGB";
        case DXGI_FORMAT_R8G8B8A8_UINT: return "RGBA8_UINT";
        case DXGI_FORMAT_R8G8B8A8_SNORM: return "RGBA8_SNORM";
        case DXGI_FORMAT_R16G16_TYPELESS: return "RG16_TYPELESS";
        case DXGI_FORMAT_R16G16_FLOAT: return "RG16F";
        case DXGI_FORMAT_R16G16_UNORM: return "RG16_UNORM";
        case DXGI_FORMAT_R16G16_UINT: return "RG16_UINT";
        case DXGI_FORMAT_R16G16_SNORM: return "RG16_SNORM";
        case DXGI_FORMAT_R16G16_SINT: return "RG16_SINT";
        case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT: return "D32F";
        case DXGI_FORMAT_R32_FLOAT: return "R32F";
        case DXGI_FORMAT_R32_UINT: return "R32_UINT";
        case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24_X8";
        case DXGI_FORMAT_R8G8_UNORM: return "RG8";
        case DXGI_FORMAT_R8G8_SNORM: return "RG8_SNORM";
        case DXGI_FORMAT_R16_TYPELESS: return "R16_TYPELESS";
        case DXGI_FORMAT_R16_FLOAT: return "R16F";
        case DXGI_FORMAT_D16_UNORM: return "D16";
        case DXGI_FORMAT_R16_UNORM: return "R16_UNORM";
        case DXGI_FORMAT_R16_UINT: return "R16_UINT";
        case DXGI_FORMAT_R8_UNORM: return "R8";
        case DXGI_FORMAT_R8_UINT: return "R8_UINT";
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "BGRA8_SRGB";
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "BGRA8_TYPELESS";
        case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
        default: {
            thread_local char buf[24];
            std::snprintf(buf, sizeof(buf), "format %d", f);
            return buf;
        }
    }
}

bool velocity_like(int f) {
    switch (f) {
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R8G8_SNORM:
            return true;
        default: return false;
    }
}

}  // namespace scs::probe_math
