#include "dlss_chain.h"

#include <algorithm>
#include <cmath>

#include "../../engine/dlss_math.h"

namespace scs::dlss_chain {

const char* role_name(Role r) {
    switch (r) {
        case Role::copyIn: return "copy in";
        case Role::smaaEdges: return "SMAA edges";
        case Role::smaaWeights: return "SMAA weights";
        case Role::smaaBlend: return "SMAA blend";
        case Role::taa: return "TAA";
        case Role::copyBack: return "copy back";
        case Role::closestDepth: return "closest depth";
        default: return "none";
    }
}

Role role_of(uint64_t id) {
    switch (id) {
        case 0xa7d091c89f069c86ull: return Role::copyIn;
        case 0xa3bc67f5019d3ed4ull: return Role::smaaEdges;
        case 0x92e50de7a5210668ull: return Role::smaaWeights;
        case 0xcdeaf248b66070b1ull: return Role::smaaBlend;
        case 0x6b3e199eb5bb6baaull: return Role::taa;
        case 0x62e1d8175f0f9afdull: return Role::copyBack;
        case 0x1f2a4a6cbc2b2434ull: return Role::closestDepth;
        default: return Role::none;
    }
}

void JitterTrack::measured(uint64_t frame, double x, double y, unsigned width, unsigned height) {
    Entry& e = ring_[frame % kRing];
    const bool handed = e.frame == frame && e.handed;
    const double hx = e.hx, hy = e.hy;
    e.frame = frame;
    e.x = x;
    e.y = y;
    e.handed = handed;
    e.hx = hx;
    e.hy = hy;
    // What was predicted for this frame (16 before's measurement, if there was one then).
    const Entry& before = ring_[(frame + kRing - kPeriod) % kRing];
    if (frame < kPeriod || before.frame != frame - kPeriod)  // (an empty slot's ~0 + 16 would wrap to 15)
        return;
    const double px = std::max(std::fabs(before.x - x) * width / 2, std::fabs(before.y - y) * height / 2);
    ++checks_;
    worstPx_ = std::max(worstPx_, px);
    if (px <= kTolerancePx) {
        bad_ = 0;
        if (++good_ >= kLockRun)
            locked_ = true;
    } else {
        ++missesTotal_;
        good_ = 0;
        if (++bad_ >= kMisses)
            locked_ = false;
    }
}

bool JitterTrack::predict(uint64_t frame, double& x, double& y) const {
    if (frame < kPeriod)
        return false;
    const Entry& e = ring_[(frame - kPeriod) % kRing];
    if (e.frame != frame - kPeriod)
        return false;
    x = e.x;
    y = e.y;
    return true;
}

void JitterTrack::handed(uint64_t frame, double x, double y) {
    Entry& e = ring_[frame % kRing];
    if (e.frame != frame) {
        e = Entry{};
        e.frame = frame;
        e.x = e.y = 0;
    }
    e.handed = true;
    e.hx = x;
    e.hy = y;
}

namespace {
double spread(const double* v, int n) {
    if (n < 2)
        return 0;
    double m = 0;
    for (int i = 0; i < n; ++i)
        m += v[i];
    m /= n;
    double s = 0;
    for (int i = 0; i < n; ++i)
        s = std::max(s, std::fabs(v[i] - m));
    return s;
}
}  // namespace

double JitterTrack::spread_x() const {
    double v[kRing];
    int n = 0;
    for (const Entry& e : ring_)
        if (e.frame != ~0ull)
            v[n++] = e.x;
    return spread(v, n);
}

double JitterTrack::spread_y() const {
    double v[kRing];
    int n = 0;
    for (const Entry& e : ring_)
        if (e.frame != ~0ull)
            v[n++] = e.y;
    return spread(v, n);
}

bool world_before(const float (&t)[14][4], double u, double v, double depth, bool keepOffset, double& bu, double& bv) {
    const double rx = u * t[13][2] + t[13][0], ry = v * t[13][3] + t[13][1];
    const double p[4] = {-depth * rx, -depth * ry, -depth, 1};
    const auto dot = [&p](const float (&r)[4]) { return r[0] * p[0] + r[1] * p[1] + r[2] * p[2] + r[3] * p[3]; };
    const double x = dot(t[0]), y = dot(t[1]), w = dot(t[3]);
    if (!(w > 1e-9))
        return false;
    bu = x / w * 0.5 + 0.5 + (keepOffset ? t[8][0] : 0.0);
    bv = -y / w * 0.5 + 0.5 + (keepOffset ? t[8][1] : 0.0);
    return true;
}

double game_compress(double c, double e) {
    const double k = std::max(c, 0.0) * e;
    return k / (1 + k);
}

double game_decompress(double x, double e) {
    const double y = std::clamp(x, 0.0, 0.999023);
    return e > 0 ? y / (e * (1 - y)) : 0.0;
}

void focus_to_eye(const double (&r)[4], double fu, double fv, double& eu, double& ev) {
    const double nx = fu * 2 - 1, ny = 1 - fv * 2;
    const double ex = (nx - r[1]) / r[0], ey = (ny - r[3]) / r[2];
    eu = ex * 0.5 + 0.5;
    ev = 0.5 - ey * 0.5;
}

void eye_to_focus(const double (&r)[4], double eu, double ev, double& fu, double& fv) {
    const double ex = eu * 2 - 1, ey = 1 - ev * 2;
    const double nx = r[0] * ex + r[1], ny = r[2] * ey + r[3];
    fu = nx * 0.5 + 0.5;
    fv = 0.5 - ny * 0.5;
}

unsigned focus_side_px(double share, unsigned eyePx, double scale) {
    const unsigned full = static_cast<unsigned>((std::max)(1.0, std::round(share * eyePx)));
    return simqvfr::dlss::render_size(full, scale);
}

double focus_jitter_px(double ndc, double remapScale, unsigned drawnPx, bool yAxis) {
    const double px = ndc * remapScale * drawnPx / 2;
    return yAxis ? -px : px;
}

}  // namespace scs::dlss_chain
