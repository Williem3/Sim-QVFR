// The clean mirror's focus layer (layer/mirror.cpp): where a pixel of the mirror's view falls in the focus layer the
// headset got over the periphery (focus_layer=1: a second projection layer; focus_layer=2: a quad per eye), so the
// mirror shows what the headset shows: the sharp focus views stacked over the periphery. Pure math, checked offline by
// tests/mirror_crop_test.cpp; the mirror's pixel shader (kShader's psf in layer/mirror.cpp) does the same per pixel,
// line for line, from the constants these functions fill.
//
// Every size here is a SUBMITTED imageRect's (offset + extent), never the swapchain image's: a layer's rect can be a row
// or a column smaller than its image (even-row rounding), and the runtime shows the rect only.
//
// Conventions (OpenXR's): a view looks down -Z, +X right, +Y up; tangent x = X / -Z, y = Y / -Z; image rows go down
// while tangent y goes up. A quad layer faces +Z of its pose, its size in metres along its own X and Y.
#pragma once

#include <cmath>
#include <cstdint>

#include "quad/mirror_crop.h"

namespace simqvfr {

struct MirrorVec3 {
    float x = 0, y = 0, z = 0;
};

struct MirrorPose {
    MirrorQuat orientation;
    MirrorVec3 position;
};

// A tangent box: left, right, up, down (left < right, down < up).
struct MirrorTan {
    float l = 0, r = 0, u = 0, d = 0;
};

inline MirrorTan mirror_tangents(const MirrorFov& fov) {
    return {std::tan(fov.left), std::tan(fov.right), std::tan(fov.up), std::tan(fov.down)};
}

// The mirror crop's tangent box in the base eye: `box` (mirror_crop's, pixels of the submitted rect from its top left)
// over a rect of `rectW` x `rectH` showing `fov`. tx = l + x / rectW * (r - l), ty = u - y / rectH * (u - d).
inline MirrorTan mirror_crop_tangents(const MirrorFov& fov, uint32_t rectW, uint32_t rectH, const MirrorBox& box) {
    const MirrorTan t = mirror_tangents(fov);
    MirrorTan c;
    if (!rectW || !rectH)
        return c;
    const float sx = (t.r - t.l) / static_cast<float>(rectW), sy = (t.u - t.d) / static_cast<float>(rectH);
    c.l = t.l + static_cast<float>(box.x) * sx;
    c.r = t.l + static_cast<float>(box.x + static_cast<int32_t>(box.width)) * sx;
    c.u = t.u - static_cast<float>(box.y) * sy;
    c.d = t.u - static_cast<float>(box.y + static_cast<int32_t>(box.height)) * sy;
    return c;
}

// Row-major 3x3 of a unit quaternion (v' = M v).
inline void mirror_quat_matrix(const MirrorQuat& q, float m[9]) {
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z, wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0] = 1 - 2 * (yy + zz), m[1] = 2 * (xy - wz), m[2] = 2 * (xz + wy);
    m[3] = 2 * (xy + wz), m[4] = 1 - 2 * (xx + zz), m[5] = 2 * (yz - wx);
    m[6] = 2 * (xz - wy), m[7] = 2 * (yz + wx), m[8] = 1 - 2 * (xx + yy);
}

inline MirrorVec3 mirror_mul(const float m[9], const MirrorVec3& v) {
    return {m[0] * v.x + m[1] * v.y + m[2] * v.z, m[3] * v.x + m[4] * v.y + m[5] * v.z,
            m[6] * v.x + m[7] * v.y + m[8] * v.z};
}

// mᵀ v: the inverse turn of a rotation matrix.
inline MirrorVec3 mirror_mul_t(const float m[9], const MirrorVec3& v) {
    return {m[0] * v.x + m[3] * v.y + m[6] * v.z, m[1] * v.x + m[4] * v.y + m[7] * v.z,
            m[2] * v.x + m[5] * v.y + m[8] * v.z};
}

// R: a direction in the base eye's view -> the same direction in the focus view's (both orientations in one space):
// R = M(focus)ᵀ M(base). Identity when the two are equal (focus_layer on ACE: the focus view has the eye's pose).
inline void mirror_base_to_focus(const MirrorQuat& base, const MirrorQuat& focus, float r[9]) {
    float b[9], f[9];
    mirror_quat_matrix(base, b);
    mirror_quat_matrix(focus, f);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[i * 3 + j] = f[0 * 3 + i] * b[0 * 3 + j] + f[1 * 3 + i] * b[1 * 3 + j] + f[2 * 3 + i] * b[2 * 3 + j];
}

// A quad layer in the base eye's view: its centre, its right and up axes (unit), its size in metres. The quad's pose
// and the eye's (the base projection view's pose) in one space.
struct MirrorQuadInEye {
    MirrorVec3 centre, right, up;
    float width = 0, height = 0;
};

inline MirrorQuadInEye mirror_quad_in_eye(const MirrorPose& eye, const MirrorPose& quad, float width, float height) {
    float e[9], q[9];
    mirror_quat_matrix(eye.orientation, e);
    mirror_quat_matrix(quad.orientation, q);
    MirrorQuadInEye out;
    const MirrorVec3 rel{quad.position.x - eye.position.x, quad.position.y - eye.position.y,
                         quad.position.z - eye.position.z};
    out.centre = mirror_mul_t(e, rel);
    out.right = mirror_mul_t(e, MirrorVec3{q[0], q[3], q[6]});  // the quad's +X in the space, then in the eye
    out.up = mirror_mul_t(e, MirrorVec3{q[1], q[4], q[7]});
    out.width = width;
    out.height = height;
    return out;
}

// The pixel at (x01, y01) of the mirror's view (0..1 over the crop, from its top left) as a direction in the base eye.
inline MirrorVec3 mirror_crop_dir(const MirrorTan& crop, float x01, float y01) {
    const float tx = crop.l + x01 * (crop.r - crop.l), ty = crop.u - y01 * (crop.u - crop.d);
    const float len = std::sqrt(tx * tx + ty * ty + 1);
    return {tx / len, ty / len, -1 / len};
}

// focus_layer=1: where direction `dir` (base eye) falls in the focus view (R: mirror_base_to_focus, `focus`: its
// tangent box). True with (u, v) over the focus view's submitted rect (0..1, v down) when inside it.
inline bool mirror_focus_projection_uv(const MirrorVec3& dir, const float r[9], const MirrorTan& focus, float& u,
                                       float& v) {
    const MirrorVec3 d = mirror_mul(r, dir);
    if (d.z >= 0)
        return false;
    const float fx = d.x / -d.z, fy = d.y / -d.z;
    if (focus.r <= focus.l || focus.u <= focus.d)
        return false;
    u = (fx - focus.l) / (focus.r - focus.l);
    v = (focus.u - fy) / (focus.u - focus.d);
    return u >= 0 && u <= 1 && v >= 0 && v <= 1;
}

// focus_layer=2: where direction `dir` (base eye, from the eye's position) meets the quad. True with (u, v) over the
// quad's submitted rect (0..1, v down) when it hits the quad in front of the eye.
inline bool mirror_focus_quad_uv(const MirrorVec3& dir, const MirrorQuadInEye& q, float& u, float& v) {
    const MirrorVec3 n{q.right.y * q.up.z - q.right.z * q.up.y, q.right.z * q.up.x - q.right.x * q.up.z,
                       q.right.x * q.up.y - q.right.y * q.up.x};
    const float denom = dir.x * n.x + dir.y * n.y + dir.z * n.z;
    if (std::fabs(denom) < 1e-6f || q.width <= 0 || q.height <= 0)
        return false;
    const float t = (q.centre.x * n.x + q.centre.y * n.y + q.centre.z * n.z) / denom;
    if (t <= 0)
        return false;
    const MirrorVec3 local{dir.x * t - q.centre.x, dir.y * t - q.centre.y, dir.z * t - q.centre.z};
    const float s = (local.x * q.right.x + local.y * q.right.y + local.z * q.right.z) / q.width;
    const float h = (local.x * q.up.x + local.y * q.up.y + local.z * q.up.z) / q.height;
    u = s + 0.5f;
    v = 0.5f - h;
    return u >= 0 && u <= 1 && v >= 0 && v <= 1;
}

// The share of a slot texture `texW` x `texH` that a copied rect `rectW` x `rectH` fills (in its top left): the focus
// rect's (u, v) times this is the texture's uv. From the submitted rect, never the source image's size.
inline void mirror_uv_extent(uint32_t rectW, uint32_t rectH, uint32_t texW, uint32_t texH, float& su, float& sv) {
    su = texW ? std::fmin(1.0f, static_cast<float>(rectW) / static_cast<float>(texW)) : 0.0f;
    sv = texH ? std::fmin(1.0f, static_cast<float>(rectH) / static_cast<float>(texH)) : 0.0f;
}

// How a focus sample goes over the base (the focus layer's layerFlags): 0 replace (no source alpha), 1 unpremultiplied
// alpha (lerp), 2 premultiplied alpha (base * (1 - a) + focus).
inline int mirror_blend_mode(bool sourceAlpha, bool unpremultiplied) {
    return !sourceAlpha ? 0 : unpremultiplied ? 1 : 2;
}

inline void mirror_blend(int mode, const float base[3], const float focus[4], float out[3]) {
    for (int i = 0; i < 3; ++i)
        out[i] = mode == 0   ? focus[i]
                 : mode == 1 ? base[i] + (focus[i] - base[i]) * focus[3]
                             : base[i] * (1 - focus[3]) + focus[i];
}

// Whether a frame had a focus layer, frame by frame (focus_layer can be 0, 1 or 2, and change live): the mirror
// decides from the layers each xrEndFrame actually submits, never from the ini. Seen: it appeared (again), or it is in
// another chain or at another rect than before (each logged once); Gone: the frame before had one, this one hasn't
// (the periphery alone, today's base-only path).
enum class MirrorFocusEvent { None, Seen, Gone };

inline MirrorFocusEvent mirror_focus_presence(bool& present, bool now, bool changed) {
    const bool was = present;
    present = now;
    if (now && (!was || changed))
        return MirrorFocusEvent::Seen;
    if (!now && was)
        return MirrorFocusEvent::Gone;
    return MirrorFocusEvent::None;
}

}  // namespace simqvfr
