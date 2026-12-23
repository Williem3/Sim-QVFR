// Frame generation's inputs from the D3D12 multi-view service (SqvfrD3D12MultiView::framegen_view): the pure rules,
// tested offline (tests/d3d12_multiview_framegen_test.cpp). No D3D12 objects here.
#pragma once

#include <cmath>
#include <cstdint>

namespace simqvfr::mv12 {

// An eye's input region in a texture the game hands its upscaler: x eye * eyeW when the texture holds both eyes side by
// side (at least twice the eye's width), else 0 (a texture of its own per eye).
inline uint32_t fg_default_base_x(int eye, uint64_t textureWidth, uint32_t eyeW) {
    return eye == 1 && eyeW && textureWidth >= 2ull * eyeW ? eyeW : 0;
}

// The z row's register (the constant buffer's float4 index) from SV_Position's x, y and w rows' (dxil ProjectionPair
// rows): y + 1 when the w row is y + 2 (a matrix's rows laid out in order), else -1 (not known: no depth terms).
inline int fg_z_row(const int (&xyw)[3]) {
    return xyw[2] == xyw[1] + 2 && xyw[1] >= 0 ? xyw[1] + 1 : -1;
}

// Depth = t0 + t1 / distance from a projection's z and w rows (clip z = z . p, clip w = w . p for p = (x, y, z, 1)): the
// z row as a w + b (0, 0, 0, 1), then depth = a + b / (w . p), and w . p the distance times the length of w's first
// three terms. A reversed infinite projection (z = (0, 0, 0, near), w = (0, 0, -1, 0)) gives 0, near; a plain one
// t0 = -P[2][2], t1 = P[3][2]. False: z isn't a multiple of w plus a constant (residual over 1e-4 of the row's scale),
// or w has no length.
inline bool fg_depth_terms(const float (&z)[4], const float (&w)[4], double& t0, double& t1,
                           double* residual = nullptr) {
    t0 = t1 = 0;
    int k = 0;
    for (int i = 1; i < 3; ++i)
        if (std::fabs(w[i]) > std::fabs(w[k])) k = i;
    const double wk = w[k];
    const double length = std::sqrt(double(w[0]) * w[0] + double(w[1]) * w[1] + double(w[2]) * w[2]);
    if (!(std::fabs(wk) > 1e-9) || !(length > 1e-9)) return false;
    const double a = z[k] / wk;
    const double b = z[3] - a * w[3];
    double scale = 1e-9, worst = 0;
    for (int i = 0; i < 4; ++i) scale = std::fmax(scale, std::fabs(double(z[i])));
    for (int i = 0; i < 3; ++i) worst = std::fmax(worst, std::fabs(z[i] - a * w[i]));
    if (residual) *residual = worst / scale;
    if (worst / scale > 1e-4 || !std::isfinite(a) || !std::isfinite(b)) return false;
    t0 = a;
    t1 = b / length;
    return true;
}

// The content's shift in pixels (x right, y down) from a jitter in NDC (x right, y up) of an eye of eyeW x eyeH, times
// `density` (a focus view's pixels per eye pixel; 1 for an eye): the unjittered point at q is drawn at q + shift.
inline void fg_content_px(const float (&ndc)[2], float eyeW, float eyeH, const float (&density)[2], float (&px)[2]) {
    px[0] = ndc[0] * eyeW * 0.5f * density[0];
    px[1] = -ndc[1] * eyeH * 0.5f * density[1];
}

// The scale an eye's copied vectors are handed with: frame generation takes render pixels towards the frame before.
// Only the game's own FSR trigger (SQVFR_FOCUS_AA_GAME_FSR) says its vectors need one (FSR's motionVectorScale: a game
// that hands UV vectors tells the render size); every other arm keeps the plain copy, as before (the start's
// focusAaMotionScale isn't applied to the eyes' copies). `convert` false: copy as they are.
struct FgEyeScale {
    bool convert = false;
    float scale[2] = {1, 1};
};
inline FgEyeScale fg_eye_scale(bool gameFsr, const float (&told)[2]) {
    FgEyeScale s;
    if (!gameFsr || !std::isfinite(told[0]) || !std::isfinite(told[1]) || told[0] == 0 || told[1] == 0) return s;
    s.scale[0] = told[0], s.scale[1] = told[1];
    s.convert = told[0] != 1 || told[1] != 1;
    return s;
}
// ... the rule before it (the tests' control): every arm a plain copy.
inline FgEyeScale fg_eye_scale_before(bool, const float (&)[2]) {
    return {};
}
// One texel as the scale pass writes it (kFgEyeScaleCs): the game's vector times the scale.
inline void fg_scaled_value(const float (&in)[2], const float (&scale)[2], float (&out)[2]) {
    for (int c = 0; c < 2; ++c) out[c] = in[c] * scale[c];
}
// The scale pass: the eye's region of the game's vectors (at `base`) times `scale` into ours at 0,0 (RG16F). Root
// constants b0: scale.xy, base.xy (uint), size.xy (uint); t0 the game's vectors, u0 ours.
inline constexpr char kFgEyeScaleCs[] = R"(
cbuffer c : register(b0) { float2 scale; uint2 base; uint2 size; };
Texture2D<float2> src : register(t0);
RWTexture2D<float2> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    dst[id.xy] = src[id.xy + base] * scale;
}
)";

// The frame delta handed with an eye's vectors (SqvfrFramegenView::frameTimeMs): the game's own FSR dispatch's
// frameTimeDelta when it is one frame generation takes (2 to 100 ms, its own window), else 0 (the core's median).
inline float fg_frame_ms(bool gameFsr, float ms) {
    return gameFsr && std::isfinite(ms) && ms >= 2.0f && ms <= 100.0f ? ms : 0.0f;
}

// The vector check ([experiment] mv12_framegen_vector_check): the median vector of one 16x16 patch of an eye's ring at
// its focus box's centre against the focus view's (less the box's move, over the density: eye pixels) at its centre.
// Both see the same scene there, so the two agree when the eye's vectors are in render pixels the right way round: their
// lengths within 0.8 to 1.25 of each other, and each axis whose motion is over the "still" threshold the same sign on
// its own (so a y sign error isn't hidden by a larger x motion).
enum class FgVectorVerdict { kStill, kPass, kCheck };
inline constexpr float kFgVectorStillPx = 0.25f;  // both under this: nothing to compare (standing still)
inline FgVectorVerdict fg_vector_verdict(const float (&eye)[2], const float (&focus)[2], float& ratio) {
    const float le = std::sqrt(eye[0] * eye[0] + eye[1] * eye[1]);
    const float lf = std::sqrt(focus[0] * focus[0] + focus[1] * focus[1]);
    ratio = lf > 1e-6f ? le / lf : 0.0f;
    if (!std::isfinite(le) || !std::isfinite(lf)) return FgVectorVerdict::kCheck;
    if (le < kFgVectorStillPx && lf < kFgVectorStillPx) return FgVectorVerdict::kStill;
    for (int c = 0; c < 2; ++c)
        if (std::fabs(focus[c]) >= kFgVectorStillPx && !(eye[c] * focus[c] > 0)) return FgVectorVerdict::kCheck;
    return ratio >= 0.8f && ratio <= 1.25f ? FgVectorVerdict::kPass : FgVectorVerdict::kCheck;
}
// ... the rule before it (the tests' control): the two vectors' dot product only.
inline FgVectorVerdict fg_vector_verdict_dot(const float (&eye)[2], const float (&focus)[2], float& ratio) {
    const float le = std::sqrt(eye[0] * eye[0] + eye[1] * eye[1]);
    const float lf = std::sqrt(focus[0] * focus[0] + focus[1] * focus[1]);
    ratio = lf > 1e-6f ? le / lf : 0.0f;
    if (le < kFgVectorStillPx && lf < kFgVectorStillPx) return FgVectorVerdict::kStill;
    const bool sameWay = eye[0] * focus[0] + eye[1] * focus[1] > 0;
    return sameWay && ratio >= 0.8f && ratio <= 1.25f ? FgVectorVerdict::kPass : FgVectorVerdict::kCheck;
}
// A texel of a half-float channel (RG16F's), as the check's read-back decodes it.
inline float fg_half(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1f, mant = h & 0x3ff;
    float v;
    if (exp == 0)
        v = std::ldexp(static_cast<float>(mant), -24);
    else if (exp == 31)
        v = mant ? NAN : INFINITY;
    else
        v = std::ldexp(static_cast<float>(mant | 0x400), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}

// Why a view's inputs are not fresh (the per-second line counts each).
enum FgWhy : int {
    kFgFresh = 0,
    kFgNoEntry,        // nothing copied for that view yet
    kFgNoImage,        // no focus image handed this session (nothing to pair the inputs with)
    kFgOtherFrame,     // no copy of the frame the focus image handed was drawn in (a skipped or late copy)
    kFgHandedAlready,  // that frame's copy was handed before (no new frame since)
    kFgReset,          // that frame's focus view history was reset: its vectors don't reach the frame before
    kFgWhys
};
inline const char* fg_why_name(int why) {
    static const char* names[kFgWhys] = {
        "fresh", "nothing copied", "no focus image", "no copy of the image's frame", "handed already", "history reset"};
    return why >= 0 && why < kFgWhys ? names[why] : "?";
}

// One ring entry as framegen_view sees it.
struct FgTag {
    bool made = false;   // copied (its textures hold this frame)
    uint64_t frame = 0;  // the frame (+1, as the service counts the frame being recorded) it was copied in
    uint64_t seq = 0;    // a number that grows with every copy of that view
    bool reset = false;  // (focus views) its history was reset: not fresh
};
// The entry to hand for `imageFrame` (the frame the focus image handed to the compositor was drawn in, 0: none yet):
// the newest made entry of that frame, fresh when not reset and newer than `handedSeq`. With none of that frame, the
// newest made entry, not fresh (the core then repeats the real frame). `index` -1: nothing made.
inline FgWhy fg_pick(const FgTag* ring, int n, uint64_t imageFrame, uint64_t handedSeq, int& index) {
    index = -1;
    int newest = -1, match = -1;
    for (int i = 0; i < n; ++i) {
        if (!ring[i].made) continue;
        if (newest < 0 || ring[i].seq > ring[newest].seq) newest = i;
        if (imageFrame && ring[i].frame == imageFrame && (match < 0 || ring[i].seq > ring[match].seq)) match = i;
    }
    if (newest < 0) return kFgNoEntry;
    if (!imageFrame) return index = newest, kFgNoImage;
    if (match < 0) return index = newest, kFgOtherFrame;
    index = match;
    if (ring[match].reset) return kFgReset;
    if (ring[match].seq <= handedSeq) return kFgHandedAlready;
    return kFgFresh;
}

}  // namespace simqvfr::mv12
