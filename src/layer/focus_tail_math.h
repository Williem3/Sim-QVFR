// The focus layer's tail (layer/focus_tail.h): the maths that carries a focus view over to the frame as it arrives
// below the other OpenXR layers. Those layers saw the periphery's projection layer alone and may have rewritten it:
// its poses (OpenXR Toolkit's canting, OXRMC's motion compensation and eye cache), its fields of view (OpenXR
// Toolkit's FOV override and zoom write the eye's whole FOV into every projection view), its image rects (upscalers).
// The focus view keeps its place in the periphery's picture: whatever happened to the periphery's view is done to it.
//
// No <windows.h>, no state: tests/focus_tail_test.cpp runs it offline.
#pragma once

#include <cmath>

#include <openxr/openxr.h>

namespace simqvfr::tailmath {

struct Vec3 {
    double x, y, z;
};

inline XrQuaternionf mul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline XrQuaternionf conj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }

// v turned by q.
inline Vec3 rotate(const XrQuaternionf& q, const Vec3& v) {
    const double x = q.x, y = q.y, z = q.z, w = q.w;
    const double tx = 2 * (y * v.z - z * v.y), ty = 2 * (z * v.x - x * v.z), tz = 2 * (x * v.y - y * v.x);
    return {v.x + w * tx + (y * tz - z * ty), v.y + w * ty + (z * tx - x * tz), v.z + w * tz + (x * ty - y * tx)};
}

// a then b's frame inside it: the pose of b's frame when b is given in a's.
inline XrPosef mul(const XrPosef& a, const XrPosef& b) {
    const Vec3 p = rotate(a.orientation, {b.position.x, b.position.y, b.position.z});
    return {mul(a.orientation, b.orientation),
            {static_cast<float>(a.position.x + p.x), static_cast<float>(a.position.y + p.y),
             static_cast<float>(a.position.z + p.z)}};
}
inline XrPosef inverse(const XrPosef& a) {
    const XrQuaternionf q = conj(a.orientation);
    const Vec3 p = rotate(q, {-a.position.x, -a.position.y, -a.position.z});
    return {q, {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}};
}

// The angle between two orientations, degrees.
inline double angle_deg(const XrQuaternionf& a, const XrQuaternionf& b) {
    const XrQuaternionf d = mul(conj(a), b);
    const double s = std::sqrt(static_cast<double>(d.x) * d.x + static_cast<double>(d.y) * d.y + static_cast<double>(d.z) * d.z);
    return 2 * std::atan2(s, std::fabs(static_cast<double>(d.w))) * 57.29577951308232;
}
inline double distance(const XrVector3f& a, const XrVector3f& b) {
    const double x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return std::sqrt(x * x + y * y + z * z);
}

// What the layers between did to the periphery's view, for the log (focus_tail.cpp: a line when it changes).
struct Change {
    bool pose = false;    // the periphery's pose moved
    bool fov = false;     // its field of view changed
    bool rect = false;    // its image rect or swapchain image changed (never carried: the focus image is its own)
    bool turned = false;  // the focus view is turned against the periphery's (ACC's shape): a changed FOV is approximate
    double poseDeg = 0, poseM = 0;
    bool any() const { return pose || fov || rect; }
    bool operator==(const Change& o) const { return pose == o.pose && fov == o.fov && rect == o.rect && turned == o.turned; }
};

constexpr double kPoseEpsDeg = 0.001;   // below it the periphery's pose counts as untouched (float copies are exact)
constexpr double kPoseEpsM = 0.00001;
constexpr double kFovEps = 0.00001;     // radians
constexpr double kTurnEps = 0.00002;    // a focus view's own turn against the periphery's, |q.xyz|

// A tangent of the periphery's view as it was sent, where the layers between put it: they show the same image over
// another field of view, so a point keeps its share of the image's width and height.
struct TangentMap {
    double sl, sr, su, sd;  // sent: tan(angleLeft), tan(angleRight), tan(angleUp), tan(angleDown)
    double al, ar, au, ad;  // arrived
    double x(double t) const { return sr == sl ? t : al + (t - sl) / (sr - sl) * (ar - al); }
    double y(double t) const { return su == sd ? t : ad + (t - sd) / (su - sd) * (au - ad); }
};

// `focusSent` carried over: `peripherySent` is the periphery's view as this layer handed it down, `peripheryArrived`
// the same view as it reached the tail. The focus view's image (subImage) is its own and stays.
// - The pose: the focus view keeps its pose relative to the periphery's (the same for AC Evo's and LMU's shape; turned
//   to the box for ACC's).
// - The field of view, when the periphery's changed. With the periphery's orientation (AC Evo, LMU, X-Plane) the box's
//   tangents go through the map exactly. Turned (ACC): the box's centre goes through the map and the view is turned
//   to it again (yaw, then pitch, as quad/focus_turn.h), its four edge midpoints through the map give the new FOV:
//   exact at those, approximate between (a turned rectangle doesn't stay one).
inline XrCompositionLayerProjectionView carry(const XrCompositionLayerProjectionView& peripherySent,
                                              const XrCompositionLayerProjectionView& peripheryArrived,
                                              const XrCompositionLayerProjectionView& focusSent, Change* what = nullptr) {
    XrCompositionLayerProjectionView out = focusSent;
    Change c;
    c.poseDeg = angle_deg(peripherySent.pose.orientation, peripheryArrived.pose.orientation);
    c.poseM = distance(peripherySent.pose.position, peripheryArrived.pose.position);
    c.pose = c.poseDeg > kPoseEpsDeg || c.poseM > kPoseEpsM;
    const XrFovf& s = peripherySent.fov;
    const XrFovf& a = peripheryArrived.fov;
    c.fov = std::fabs(s.angleLeft - a.angleLeft) > kFovEps || std::fabs(s.angleRight - a.angleRight) > kFovEps ||
            std::fabs(s.angleUp - a.angleUp) > kFovEps || std::fabs(s.angleDown - a.angleDown) > kFovEps;
    const XrSwapchainSubImage& si = peripherySent.subImage;
    const XrSwapchainSubImage& ai = peripheryArrived.subImage;
    c.rect = si.swapchain != ai.swapchain || si.imageArrayIndex != ai.imageArrayIndex ||
             si.imageRect.offset.x != ai.imageRect.offset.x || si.imageRect.offset.y != ai.imageRect.offset.y ||
             si.imageRect.extent.width != ai.imageRect.extent.width || si.imageRect.extent.height != ai.imageRect.extent.height;
    // The focus view in the periphery's frame, as sent.
    XrPosef rel = mul(inverse(peripherySent.pose), focusSent.pose);
    const XrQuaternionf rq = rel.orientation;
    c.turned = std::sqrt(static_cast<double>(rq.x) * rq.x + static_cast<double>(rq.y) * rq.y + static_cast<double>(rq.z) * rq.z) > kTurnEps;
    if (c.fov) {
        const TangentMap m{std::tan(s.angleLeft), std::tan(s.angleRight), std::tan(s.angleUp), std::tan(s.angleDown),
                           std::tan(a.angleLeft), std::tan(a.angleRight), std::tan(a.angleUp), std::tan(a.angleDown)};
        const double fl = std::tan(focusSent.fov.angleLeft), fr = std::tan(focusSent.fov.angleRight),
                     fu = std::tan(focusSent.fov.angleUp), fd = std::tan(focusSent.fov.angleDown);
        if (!c.turned) {
            out.fov = {static_cast<float>(std::atan(m.x(fl))), static_cast<float>(std::atan(m.x(fr))),
                       static_cast<float>(std::atan(m.y(fu))), static_cast<float>(std::atan(m.y(fd)))};
        } else {
            // A direction of the focus view's frame (tangents tx, ty), in the periphery's frame, through the map.
            const auto mapped = [&](double tx, double ty) {
                const Vec3 d = rotate(rq, {tx, ty, -1});
                const double z = d.z < -1e-6 ? -d.z : 1e-6;
                return Vec3{m.x(d.x / z), m.y(d.y / z), -1};
            };
            const double cx = 0.5 * (fl + fr), cy = 0.5 * (fu + fd);
            const Vec3 centre = mapped(cx, cy);
            const double yaw = -std::atan(centre.x), pitch = std::atan(centre.y / std::sqrt(1 + centre.x * centre.x));
            const XrQuaternionf qYaw{0, static_cast<float>(std::sin(yaw / 2)), 0, static_cast<float>(std::cos(yaw / 2))};
            const XrQuaternionf qPitch{static_cast<float>(std::sin(pitch / 2)), 0, 0, static_cast<float>(std::cos(pitch / 2))};
            const XrQuaternionf turn = mul(qYaw, qPitch);
            // An edge midpoint through the map, in the newly turned frame, as a tangent there.
            const auto in_new = [&](double tx, double ty, bool horizontal) {
                const Vec3 d = rotate(conj(turn), mapped(tx, ty));
                const double z = d.z < -1e-6 ? -d.z : 1e-6;
                return horizontal ? d.x / z : d.y / z;
            };
            out.fov = {static_cast<float>(std::atan(in_new(fl, cy, true))), static_cast<float>(std::atan(in_new(fr, cy, true))),
                       static_cast<float>(std::atan(in_new(cx, fu, false))), static_cast<float>(std::atan(in_new(cx, fd, false)))};
            rel.orientation = turn;  // (the box's centre was at the focus frame's own centre offset; folded into the FOV)
        }
    }
    if (c.pose || (c.fov && c.turned))
        out.pose = mul(peripheryArrived.pose, rel);
    if (what)
        *what = c;
    return out;
}

// The arriving frame's layer that is the periphery this layer sent: the first projection layer of two or more views
// whose first two views read the swapchains it was sent with (the layers between keep the game's swapchain handles:
// OpenXR Toolkit copies its processed image back into the same chain). -1: none (a layer below replaced it).
inline int find_periphery(const XrFrameEndInfo& info, XrSwapchain eye0, XrSwapchain eye1) {
    for (uint32_t i = 0; i < info.layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info.layers[i];
        if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION)
            continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        if (proj->viewCount >= 2 && proj->views && proj->views[0].subImage.swapchain == eye0 &&
            proj->views[1].subImage.swapchain == eye1)
            return static_cast<int>(i);
    }
    return -1;
}

}  // namespace simqvfr::tailmath
