// The vector helper's maths (engine/vectors_service.h, SqvfrHost::vectors_make): the matrices its shader takes, from a
// mod's view and projection of two frames and the core's located eye poses. Matrices as dlss_math.h: 4x4 row-major,
// row vectors (clip = v M). Header-only, for tests/vectors_service_test.cpp.
#pragma once

#include <cmath>

#include "dlss_math.h"

namespace simqvfr::vectors {

using dlss::M4;

// A perspective projection the head's options can use: no w from x or y, w = +z (Direct3D's left-handed view space, +z
// forward) or w = -z (OpenXR's eye frame, -z forward). `zSign` the sign of w's z. False: neither shape.
inline bool head_projection(const M4& p, double& zSign) {
    const double tol = 1e-6;
    if (std::fabs(p[3]) > tol || std::fabs(p[7]) > tol || std::fabs(p[15]) > tol ||
        std::fabs(std::fabs(p[11]) - 1) > tol)
        return false;
    zSign = p[11] > 0 ? 1.0 : -1.0;
    return true;
}

// The depth terms (depth = a + b / distance) a projection of that shape writes.
inline void projection_depth_terms(const M4& p, double zSign, double& a, double& b) {
    a = zSign > 0 ? p[10] : -p[10];
    b = p[14];
}

// The eye's view matrix in the tracking space from its OpenXR pose (orientation x, y, z, w; position), into the mod's
// view space: dlss::head_view's for +z forward (zSign 1), the eye's own frame for -z forward (zSign -1).
inline M4 head_view(const double q[4], const double t[3], double zSign) {
    if (zSign > 0) return dlss::head_view(q, t);
    M4 flip = dlss::identity();
    flip[10] = -1;  // head_view turns the eye's -z into +z; turned back
    return dlss::mul(dlss::head_view(q, t), flip);
}

// This frame's view x projection as the image was drawn: the jitter (render pixels, x right, y down) as a clip shift.
inline M4 rendered(const M4& view, const M4& projection, double jx, double jy, unsigned width, unsigned height) {
    double cx = 0, cy = 0;
    dlss::clip_shift_for(jx, jy, width, height, cx, cy);
    return dlss::mul(dlss::mul(view, projection), dlss::clip_shift(cx, cy));
}

// What the shader takes for one view: `world` this frame's clip as drawn -> the frame before's without jitter, through
// the world; `head` the same through the tracking space (what stands still in it moves with the head alone);
// `clipToTracking` this frame's clip as drawn -> the tracking space. `clipX`, `clipY`: this frame's clip shift.
struct Matrices {
    M4 world = dlss::identity(), head = dlss::identity(), clipToTracking = dlss::identity();
    double clipX = 0, clipY = 0;
    bool headOk = false;  // `head` and `clipToTracking` made
};

// False: this frame's view x projection can't be inverted. `headNow`, `headBefore` null: no head path (headOk false).
inline bool matrices(const M4& view, const M4& projection, const M4& viewBefore, const M4& projectionBefore, double jx,
                     double jy, unsigned width, unsigned height, const M4* headNow, const M4* headBefore,
                     Matrices& out) {
    out = Matrices();
    dlss::clip_shift_for(jx, jy, width, height, out.clipX, out.clipY);
    const M4 drawn = rendered(view, projection, jx, jy, width, height);
    if (!dlss::reprojection(drawn, dlss::mul(viewBefore, projectionBefore), out.world)) return false;
    if (headNow && headBefore) {
        const M4 headDrawn = rendered(*headNow, projection, jx, jy, width, height);
        out.headOk = dlss::reprojection(headDrawn, dlss::mul(*headBefore, projectionBefore), out.head) &&
                     dlss::invert(headDrawn, out.clipToTracking);
    }
    return true;
}

// A focus view's head view from its eye's of the same frame: tracking -> world through the eye (head view x the eye's
// view inverted), then the focus camera's view. False: the eye's view can't be inverted.
inline bool focus_head_view(const M4& eyeHead, const M4& eyeView, const M4& focusView, M4& out) {
    M4 inverse;
    if (!dlss::invert(eyeView, inverse)) return false;
    out = dlss::mul(dlss::mul(eyeHead, inverse), focusView);
    return true;
}

}  // namespace simqvfr::vectors
