// The clean mirror's view (layer/mirror.cpp): which rectangle of an eye's final image the mirror shows. Pure math,
// so tests/mirror_crop_test.cpp checks it offline.
//
// An eye's image in a projection layer is a flat (rectilinear) picture over that eye's FOV, so any rectangle of it in
// tangent space is itself a flat picture: the mirror is a crop, no warp. The crop is centred on the head's forward
// direction (the middle of the two eyes' orientations), not the eye's own axis: on a canted headset (Pimax) each eye's
// axis turns outwards by up to ~10 degrees, and a crop on it would look off to one side.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace simqvfr {

struct MirrorQuat {
    float x = 0, y = 0, z = 0, w = 1;
};

struct MirrorFov {  // XrFovf's angles, radians (left and down negative)
    float left = 0, right = 0, up = 0, down = 0;
};

struct MirrorBox {  // pixels of the eye's image rectangle, from its top left
    int32_t x = 0, y = 0;
    uint32_t width = 0, height = 0;
    bool ok() const { return width >= 16 && height >= 16; }
};

// Where the head's forward direction falls in eye `eyeQ`'s tangent plane, given both eyes' orientations (same space).
// Returns false when the two are opposite enough that the middle means nothing (never with a real headset).
inline bool mirror_forward_in_eye(const MirrorQuat& eyeQ, const MirrorQuat& left, const MirrorQuat& right, float& tx,
                                  float& ty) {
    // The middle orientation: the normalized sum, the second flipped into the first's hemisphere.
    const float dot = left.x * right.x + left.y * right.y + left.z * right.z + left.w * right.w;
    const float s = dot < 0 ? -1.0f : 1.0f;
    MirrorQuat m{left.x + s * right.x, left.y + s * right.y, left.z + s * right.z, left.w + s * right.w};
    const float len = std::sqrt(m.x * m.x + m.y * m.y + m.z * m.z + m.w * m.w);
    if (len < 1e-4f)
        return false;
    m = {m.x / len, m.y / len, m.z / len, m.w / len};
    // The head's forward, -Z of the middle orientation, in eye space: conj(eyeQ) * m * (0, 0, -1).
    auto rotate = [](const MirrorQuat& q, float vx, float vy, float vz, float& ox, float& oy, float& oz) {
        // v' = v + 2 * cross(q.xyz, cross(q.xyz, v) + q.w * v)
        const float cx = q.y * vz - q.z * vy + q.w * vx;
        const float cy = q.z * vx - q.x * vz + q.w * vy;
        const float cz = q.x * vy - q.y * vx + q.w * vz;
        ox = vx + 2 * (q.y * cz - q.z * cy);
        oy = vy + 2 * (q.z * cx - q.x * cz);
        oz = vz + 2 * (q.x * cy - q.y * cx);
    };
    float wx, wy, wz;
    rotate(m, 0, 0, -1, wx, wy, wz);
    const MirrorQuat inv{-eyeQ.x, -eyeQ.y, -eyeQ.z, eyeQ.w};
    float ex, ey, ez;
    rotate(inv, wx, wy, wz, ex, ey, ez);
    if (ez > -1e-3f)  // behind or beside the eye
        return false;
    tx = ex / -ez;
    ty = ey / -ez;
    return true;
}

// The crop's size in pixels: a `fovDegrees`-wide view (horizontal) at `aspectW`:`aspectH`, at the eye image's own
// pixel density, shrunk (keeping the aspect) to fit inside the eye's FOV around the centre (tx, ty). The size does not
// depend on the centre's exact value except through that fit, so it stays put frame to frame.
inline MirrorBox mirror_crop(const MirrorFov& fov, uint32_t rectW, uint32_t rectH, float tx, float ty, int fovDegrees,
                             int aspectW, int aspectH) {
    MirrorBox box;
    const float tanL = std::tan(fov.left), tanR = std::tan(fov.right);
    const float tanU = std::tan(fov.up), tanD = std::tan(fov.down);
    const float spanX = tanR - tanL, spanY = tanU - tanD;
    if (spanX <= 1e-4f || spanY <= 1e-4f || rectW < 16 || rectH < 16 || aspectW <= 0 || aspectH <= 0)
        return box;
    tx = std::clamp(tx, tanL, tanR);
    ty = std::clamp(ty, tanD, tanU);
    const float deg = static_cast<float>(std::clamp(fovDegrees, 10, 170));
    float halfW = std::tan(deg * 0.5f * 3.14159265f / 180.0f);
    float halfH = halfW * static_cast<float>(aspectH) / static_cast<float>(aspectW);
    // Fit: the largest scale (<= 1) keeping the whole crop inside the FOV around the centre.
    float scale = 1.0f;
    scale = std::min(scale, (tanR - tx) / halfW);
    scale = std::min(scale, (tx - tanL) / halfW);
    scale = std::min(scale, (tanU - ty) / halfH);
    scale = std::min(scale, (ty - tanD) / halfH);
    if (scale <= 0.02f)
        return box;
    halfW *= scale;
    halfH *= scale;
    const float pxPerTanX = rectW / spanX, pxPerTanY = rectH / spanY;
    uint32_t w = static_cast<uint32_t>(2 * halfW * pxPerTanX) & ~1u;  // even sizes: video encoders want them
    uint32_t h = static_cast<uint32_t>(2 * halfH * pxPerTanY) & ~1u;
    w = std::min(w, rectW & ~1u);
    h = std::min(h, rectH & ~1u);
    // Image rows go down while tangent y goes up.
    const float cx = (tx - tanL) * pxPerTanX, cy = (tanU - ty) * pxPerTanY;
    int32_t x = static_cast<int32_t>(std::lround(cx - w * 0.5f));
    int32_t y = static_cast<int32_t>(std::lround(cy - h * 0.5f));
    x = std::clamp<int32_t>(x, 0, static_cast<int32_t>(rectW - w));
    y = std::clamp<int32_t>(y, 0, static_cast<int32_t>(rectH - h));
    box = {x, y, w, h};
    return box;
}

// The Spout feed's height for a width at the view's aspect (16:9: the crop is 16:9 in angle, though its pixels need
// not be: an eye image's pixels aren't always square in angle), even.
inline uint32_t mirror_feed_height(uint32_t width, uint32_t aspectW, uint32_t aspectH) {
    if (!aspectW || !aspectH)
        return 0;
    const uint32_t h = static_cast<uint32_t>(std::lround(static_cast<double>(width) * aspectH / aspectW));
    return std::max<uint32_t>(2, h & ~1u);
}

}  // namespace simqvfr
