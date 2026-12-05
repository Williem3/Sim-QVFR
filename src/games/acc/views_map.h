// How ACC's four views map onto UE 4.26's stereo passes (pure; views.cpp patches them in, tests check them).
// Views follow views4_layout.h: 0 and 1 the eyes' outer views, 2 and 3 their focus views, in eye columns of one
// target (0 | 1 over 2 | 3): instanced stereo draws each pair from x = 0, halved, so a pair's views sit side by side
// from x = 0 at one width; each pair has its own (views.cpp sets each pair's instanced stereo width). OpenComposite
// copies the whole texture ACC submits into each eye's swapchain, so a view needn't stay in its eye's half.
// UE's passes: eSSP_FULL 0, eSSP_LEFT_EYE 1, eSSP_RIGHT_EYE 2, eSSP_LEFT_EYE_SIDE 3, eSSP_RIGHT_EYE_SIDE 4,
// as Epic's 4.26 OpenXR plugin maps them for quad views (pass = eSSP_LEFT_EYE + view).
#pragma once

#include <algorithm>
#include <cmath>

#include "../../quad/focus_turn.h"
#include "../../quad/views4_layout.h"
#include "../adapter.h"

namespace acc {

inline constexpr int kPassFull = 0, kPassLeft = 1, kPassRight = 2, kPassLeftSide = 3, kPassRightSide = 4;
inline constexpr int kViews = 4;

inline int views_for(bool stereo) { return stereo ? kViews : 1; }
inline int pass_for_view(bool stereo, unsigned view) { return stereo ? kPassLeft + static_cast<int>(view) : kPassFull; }
// eSSP_FULL is view 0, as in the engine's default.
inline unsigned view_for_pass(int pass) { return pass <= kPassLeft ? 0u : static_cast<unsigned>(pass - kPassLeft); }
// The eye a pass belongs to (a side pass is its eye's focus view).
inline int eye_pass(int pass) { return pass >= kPassLeftSide ? pass - 2 : pass; }
// Primary passes draw meshes; under instanced stereo each draws itself and the next pass (UE 4.26 pairs pass n
// with n + 1), so the focus views are a second pair, led by the left one, as the eyes are by the left eye.
inline bool primary_pass(int pass) { return pass == kPassFull || pass == kPassLeft || pass == kPassLeftSide; }

// A stereo pass's view in the target (its width, height) the game sized for all four
// (simqvfr::views4_rect_eye_columns).
struct PassRect {
    int x = 0, y = 0, width = 0, height = 0;
};
inline PassRect pass_rect(const simqvfr::Views4Layout& layout, int pass, int targetWidth, int targetHeight) {
    const simqvfr::ViewRect r =
        simqvfr::views4_rect_eye_columns(layout, static_cast<int>(view_for_pass(pass)), targetWidth, targetHeight);
    return {r.left, r.top, r.width, r.height};
}

// Instanced stereo (UE 4.26): a pair draws in one viewport from x = 0 to its InstancedStereoWidth, and its vertex
// shader halves x and shifts each view into its side: x' = x * P / 2 + (right ? 1 : -1) * (1 - P / 2), P being
// HMDEyePaddingOffset. P as UE computes it from a pair's final rects (min x, min y, max x, max y): the views' share of
// the span from the left view's left edge to the right view's right edge (the rest is the gap between them).
inline double eye_padding_offset(const int (&left)[4], const int (&right)[4]) {
    const double span = right[2] - left[0], gap = right[0] - left[2];
    return span > 0 ? (span - gap) / span : 1.0;
}
// The pixel columns [x0, x1) view `right` (0 or 1) of a pair lands on, in a viewport `width` wide from x = 0 with
// padding offset `p`.
inline void instanced_span(double width, double p, bool right, double& x0, double& x1) {
    const double s = right ? 1.0 : -1.0, a = -p / 2 + s * (1 - p / 2), b = p / 2 + s * (1 - p / 2);
    x0 = (a + 1) / 2 * width;
    x1 = (b + 1) / 2 * width;
}

// Live resolution: a layout AdjustViewRect handed out (the launch one, or a live one), with its views' sizes in the
// target it was handed out for. The render thread finds which one a frame was rendered with from that frame's final
// rects (match_layout), so the composition reads each frame where it was drawn, whatever the game thread chose since.
struct HandedLayout {
    simqvfr::Views4Layout layout;
    int size[kViews][2] = {};  // each view's width, height
};
inline HandedLayout handed_layout(const simqvfr::Views4Layout& layout, int targetWidth, int targetHeight) {
    HandedLayout h;
    h.layout = layout;
    for (int v = 0; v < kViews; ++v) {
        const PassRect r = pass_rect(layout, kPassLeft + v, targetWidth, targetHeight);
        h.size[v][0] = r.width;
        h.size[v][1] = r.height;
    }
    return h;
}
inline bool same_sizes(const HandedLayout& a, const HandedLayout& b) {
    for (int v = 0; v < kViews; ++v)
        if (a.size[v][0] != b.size[v][0] || a.size[v][1] != b.size[v][1])
            return false;
    return true;
}
// The newest of `layouts` (oldest first, `count` of them) whose sizes the frame's final rects (min x, min y, max x,
// max y per view, as SetFinalViewRect gives them) have, at one scale (the renderer's resolution fraction: the final
// rects are the handed-out ones scaled, their places rounded); -1 for none.
inline int match_layout(const HandedLayout* layouts, int count, const int (&finalRects)[kViews][4]) {
    double w[kViews], h[kViews];
    for (int v = 0; v < kViews; ++v) {
        w[v] = finalRects[v][2] - finalRects[v][0];
        h[v] = finalRects[v][3] - finalRects[v][1];
        if (!(w[v] > 0 && h[v] > 0))
            return -1;
    }
    for (int i = count - 1; i >= 0; --i) {
        const HandedLayout& l = layouts[i];
        if (l.size[0][0] <= 0)
            continue;
        const double scale = w[0] / l.size[0][0];
        bool match = scale > 0.2;
        for (int v = 0; v < kViews && match; ++v)
            for (int axis = 0; axis < 2 && match; ++axis) {
                const double want = scale * l.size[v][axis], got = axis ? h[v] : w[v];
                match = std::fabs(got - want) <= std::max(2.0, 0.01 * want);
            }
        if (match)
            return i;
    }
    return -1;
}

// Sim-QVFR's DLSS on the focus views (four views, views_set_focus_render): ACC's family renders at 1.0 (the eyes at
// their output size, DLAA), and the focus pair's ViewRects are made smaller inside the ones UE gave them, so ACC's
// DLSS upscales them to their output at the focus mode. UE sized its targets from its own rects already
// (ComputeFamilySize runs before SetFinalViewRect), so a rect only ever shrinks: never past UE's own.
// `ue`: the focus pair's rects as UE set them (min x, min y, max x, max y; left then right); `output`: their output
// rects (x, y, width, height; AdjustViewRect's); `fraction`: the mode's share of the output each way.
// Each view keeps UE's top-left; both views one size (an instanced pair draws them at one width); each axis even, at
// least kFocusRenderMin (or UE's own if that is smaller), never larger than UE's (an axis UE already made that small
// keeps UE's size, odd or not). Answer: Written (out set), Unchanged (out =
// ue: fraction 1, or UE's already as small), or Refused (`why` says which input; nothing to write).
inline constexpr int kFocusRenderMin = 64;
enum class FocusRender { Written, Unchanged, Refused };
inline FocusRender focus_render_rects(const int (&ue)[2][4], const int (&output)[2][4], double fraction, int (&out)[2][4],
                                      const char** why = nullptr) {
    const auto refuse = [&](const char* w) {
        if (why)
            *why = w;
        return FocusRender::Refused;
    };
    for (int v = 0; v < 2; ++v)
        for (int i = 0; i < 4; ++i)
            out[v][i] = ue[v][i];
    if (!(fraction > 0.0) || !(fraction <= 1.0))
        return refuse("the fraction isn't in (0, 1]");
    int ueW = 0, ueH = 0, outW = 0, outH = 0;
    for (int v = 0; v < 2; ++v) {
        const int w = ue[v][2] - ue[v][0], h = ue[v][3] - ue[v][1];
        if (ue[v][0] < 0 || ue[v][1] < 0 || w <= 0 || h <= 0)
            return refuse("a focus view's rect from UE is empty");
        if (output[v][2] <= 0 || output[v][3] <= 0)
            return refuse("a focus view's output rect isn't known");
        ueW = v ? std::min(ueW, w) : w;
        ueH = v ? std::min(ueH, h) : h;
        outW = v ? std::min(outW, output[v][2]) : output[v][2];
        outH = v ? std::min(outH, output[v][3]) : output[v][3];
    }
    if (ue[1][0] < ue[0][2])
        return refuse("the right focus view's rect starts inside the left one's");
    if (fraction >= 0.999)
        return FocusRender::Unchanged;
    const auto size = [](int output, double f, int ueSize) {
        int s = static_cast<int>(std::lround(output * f)) & ~1;  // even
        s = std::max(s, std::min(kFocusRenderMin, ueSize));
        return std::min(s, ueSize);
    };
    const int w = size(outW, fraction, ueW), h = size(outH, fraction, ueH);
    bool changed = false;
    for (int v = 0; v < 2; ++v) {
        out[v][2] = ue[v][0] + w;
        out[v][3] = ue[v][1] + h;
        changed = changed || out[v][2] != ue[v][2] || out[v][3] != ue[v][3];
    }
    return changed ? FocusRender::Written : FocusRender::Unchanged;
}

// The view tangents (left, right, up, down; OpenXR's: x right, y up) a UE 4.26 projection renders. UE's FMatrix is
// row-major for row vectors, as SteamVR's GetStereoProjectionMatrix fills it from GetProjectionRaw (OpenComposite: the
// located FOV): [0] = 2 / (r - l), [8] = -(r + l) / (r - l) (it passes Right and Left swapped, then negates them), [5]
// = 2 / (u - d), [9] = -(u + d) / (u - d), reversed infinite depth in [11] and [14]. Both off-centre terms have the
// opposite sign of ACE's projections (focus_turn.h projection_tangents): reading the horizontal one with ACE's mirrored
// every eye left to right (docs/recon-acc.md, twenty-fourth run), and the vertical one flipped every eye upside down,
// seen once the FOV crop made the eyes' FOV uneven vertically (a live top crop of 21% moved what was read as the bottom
// edge). False for anything that is not such a projection.
inline bool ue_projection_tangents(const float (&m)[16], float (&tan)[4]) {
    if (!(m[0] > 0.01f && m[5] > 0.01f && std::isfinite(m[8]) && std::isfinite(m[9])))
        return false;
    tan[0] = (-1 - m[8]) / m[0];
    tan[1] = (1 - m[8]) / m[0];
    tan[2] = (1 - m[9]) / m[5];
    tan[3] = (-1 - m[9]) / m[5];
    return true;
}

// A focus view's projection: its eye's (ue_projection_tangents), narrowed to the focus box (`fractionX` of the eye's
// tangent width, `fractionY` of its height), centred on the eye's forward axis, depth kept. The same box ACE's
// focus views get (focus_extents). False, `m` unchanged: no box (`fractionX` <= 0, the focus views copy the eyes)
// or not such a projection.
inline bool focus_projection(float (&m)[16], double fractionX, double fractionY) {
    float tan[4];
    if (!(fractionX > 0) || !ue_projection_tangents(m, tan))
        return false;
    double hw = 0, hh = 0;
    simqvfr::focus_extents(tan, fractionX, fractionY > 0 ? fractionY : fractionX, hw, hh);
    m[0] = static_cast<float>(1.0 / hw);  // 2 / (r - l) with r = -l = hw
    m[5] = static_cast<float>(1.0 / hh);
    m[8] = 0.0f;
    m[9] = 0.0f;
    return true;
}

// UE 4.26's FQuat (X, Y, Z, W as floats; left-handed, X forward, Y right, Z up) of an OpenXR rotation (right-handed,
// x right, y up, looking down -z), as Epic's OpenXR plugin converts it (ToFQuat: -z, x, y, -w).
struct UeQuat {
    float x = 0, y = 0, z = 0, w = 1;
};
inline UeQuat ue_quat(const XrQuaternionf& q) { return {-q.z, q.x, q.y, -q.w}; }
// a * b: b first, then a (FQuat's operator*). A rotation in an orientation's own frame goes on the right.
inline UeQuat ue_mul(const UeQuat& a, const UeQuat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
// A vector rotated by q.
inline void ue_rotate(const UeQuat& q, const float (&v)[3], float (&out)[3]) {
    const UeQuat p{v[0], v[1], v[2], 0};
    const UeQuat c{-q.x, -q.y, -q.z, q.w};
    const UeQuat r = ue_mul(ue_mul(q, p), c);
    out[0] = r.x;
    out[1] = r.y;
    out[2] = r.z;
}

// A frame's record from its four views as rendered (the render thread, after the late update): each view's
// ViewMatrix (row-major, row vectors, world to UE view space: x right, y up, z forward) and its ProjectionNoAAMatrix
// (no temporal jitter). The outer and focus tangents from the projections; each focus view's turn against its eye
// from the two view matrices' rotations, as the composition takes it (to_matrix(qconj(turn)) takes a direction in
// the eye's frame into the focus view's, OpenXR's axes: x right, y up, -z forward). False: a projection unreadable
// or a view rotation not proper (a mirrored capture), the record left as it was.
inline bool rendered_frame(const float (&view)[4][16], const float (&projection)[4][16], simqvfr::Views4Frame& f) {
    simqvfr::Views4Frame out{};
    float rotation[4][9];
    for (int v = 0; v < 4; ++v) {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                rotation[v][r * 3 + c] = view[v][r * 4 + c];
        const float* m = rotation[v];
        const float det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
                          m[2] * (m[3] * m[7] - m[4] * m[6]);
        if (!(det > 0.98f && det < 1.02f))
            return false;
    }
    for (int e = 0; e < 2; ++e) {
        if (!ue_projection_tangents(projection[e], out.outerTan[e]) ||
            !ue_projection_tangents(projection[e + 2], out.focusTan[e]))
            return false;
        // Eye view direction d_e = Re^T w, focus d_f = Rf^T w, so d_f = Rf^T Re d_e; then z flipped both sides.
        const float* re = rotation[e];
        const float* rf = rotation[e + 2];
        float m[9];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) {
                float sum = 0;
                for (int k = 0; k < 3; ++k)
                    sum += rf[k * 3 + i] * re[k * 3 + j];
                m[i * 3 + j] = ((i == 2) != (j == 2)) ? -sum : sum;
            }
        out.turn[e] = simqvfr::qconj(simqvfr::from_matrix(m));
    }
    f = out;
    return true;
}

}  // namespace acc
