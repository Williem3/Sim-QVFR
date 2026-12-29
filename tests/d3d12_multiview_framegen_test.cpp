// Offline check of frame generation's inputs from the D3D12 multi-view service (engine/d3d12_multiview_framegen_logic.h,
// SqvfrD3D12MultiView::framegen_view): the jitter as the content's shift (each eye's own drawn offsets, ACE's numbers),
// the depth terms from a projection's z and w rows, a copy paired with the focus image of its frame (fresh once), a
// reset focus view never fresh, and an eye's default input base; and [experiment] framegen_msaa_vectors's pre-flight
// through the service's own hooks on WARP (pf::preflight). Each rung prints its verdict line and a control.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "engine/d3d12_multiview.h"
#include "engine/d3d12_multiview_framegen_logic.h"
#include "engine/d3d12_multiview_logic.h"
#include "engine/dxil_rewrite.h"
#include "engine/multiview/logic_msaa_vectors.h"
#include "engine/multiview/msaa_vectors_tests.h"
#include "layer/framegen_paced/warp.h"
#include "test_util.h"

namespace mv = simqvfr::mv12;

namespace {

void jitter_checks() {
    // ACE (ace-framegen1): NGX told -0.375, -0.0556 for eye 0; ACE draws half its x and the content moves against the
    // sample: content 0.1875, 0.0556 eye px. Drawn offsets of a 2076 x 1667 eye that carry that: x NDC 0.1875 / (W/2),
    // y NDC -0.0556 / (H/2) (y up), around each eye's static asymmetry. The right eye's y runs the other way.
    const float W = 2076, H = 1667;
    const float jx[4] = {0.1875f, -0.125f, 0.3125f, -0.375f}, jy[4] = {0.0556f, -0.1111f, 0.1667f, -0.1112f};
    const float staticX[2] = {-0.08f, 0.08f}, staticY = 0.012f;
    mv::OffsetJitter own[2];
    mv::OffsetJitter shared;  // (the focus_aa rule: y the mean of both eyes)
    for (uint64_t f = 1; f <= 16; ++f) {
        const int k = static_cast<int>((f - 1) % 4);
        const float nx = jx[k] / (W * 0.5f), ny = -jy[k] / (H * 0.5f);
        const float left[2] = {staticX[0] + nx, staticY + ny}, right[2] = {staticX[1] + nx, staticY - ny};
        own[0].add(f, left[0], right[0], left[1]);
        own[1].add(f, left[0], right[0], right[1]);
        shared.add(f, left[0], right[0], (left[1] + right[1]) * 0.5f);
    }
    const float one[2] = {1, 1};
    float j0[2], j1[2], js[2], px0[2], px1[2], pxs[2];
    const bool ok0 = own[0].ndc(13, j0), ok1 = own[1].ndc(13, j1), oks = shared.ndc(13, js);
    mv::fg_content_px(j0, W, H, one, px0);
    mv::fg_content_px(j1, W, H, one, px1);
    mv::fg_content_px(js, W, H, one, pxs);
    // frame 13 is phase 0: eye 0 content 0.1875, 0.0556; the right eye's y the other way
    const bool pass = ok0 && ok1 && close_to(px0[0], 0.1875, 1e-3) && close_to(px0[1], 0.0556, 1e-3) &&
                      close_to(px1[0], 0.1875, 1e-3) && close_to(px1[1], -0.0556, 1e-3);
    std::printf(
        "ace gate p1-jitter: eye0=%.4f,%.4f eye1=%.4f,%.4f (NGX -0.375,-0.0556 -> content 0.1875,0.0556) -> %s\n",
        px0[0], px0[1], px1[0], px1[1], pass ? "PASS" : "CHECK (the content's shift off ACE's numbers)");
    check(pass,
          "jitter: each eye's drawn offsets give the content's shift ACE's NGX numbers say, the right eye's y "
          "the other way");
    // Control: focus_aa's shared y (the mean of both eyes) loses a y that runs the other way in the right eye.
    const bool control = oks && close_to(pxs[1], 0.0556, 1e-3);
    std::printf("ace gate p1-jitter control: shared-y=%.4f,%.4f -> %s\n", pxs[0], pxs[1],
                control ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!control, "jitter control: the eyes' shared y cancels a flipped right eye (why each eye reads its own)");
    // Drawn minus plain (focus_aa's jitter_of): a game that jitters both projections shows no jitter there.
    mv::JitterRows rows{};
    const float w[4] = {0, 0, -1, 0};
    for (int i = 0; i < 4; ++i) rows.drawn[2][i] = rows.plain[2][i] = w[i];
    rows.drawn[0][2] = rows.plain[0][2] = -(staticX[0] + jx[0] / (W * 0.5f));
    float dp[2], residual;
    const bool same = mv::jitter_of(rows, W, H, dp, residual) && dp[0] == 0 && dp[1] == 0;
    std::printf("ace gate p1-jitter drawn-plain: %.4f,%.4f -> %s\n", dp[0], dp[1],
                same ? "FAIL as it must (both projections jittered: the drawn offsets are the source)" : "CHECK");
    check(same, "jitter: drawn minus plain reads 0 where the game jitters both projections");
}

void depth_checks() {
    // A reversed infinite projection, near 0.1: z row (0, 0, 0, 0.1), w row (0, 0, -1, 0): depth = 0 + 0.1 / d.
    const float zInf[4] = {0, 0, 0, 0.1f}, w[4] = {0, 0, -1, 0};
    double t0 = -1, t1 = -1, r = 1;
    const bool inf = mv::fg_depth_terms(zInf, w, t0, t1, &r);
    // A reversed finite one, near 0.1, far 10000 (right-handed: w = -z): z' = n/(f-n) z + f n/(f-n).
    const double n = 0.1, fa = 10000;
    const float zFin[4] = {0, 0, static_cast<float>(n / (fa - n)), static_cast<float>(fa * n / (fa - n))};
    double u0 = 0, u1 = 0;
    const bool fin = mv::fg_depth_terms(zFin, w, u0, u1);
    // at a distance of 25 m: the projection's own depth against the terms'
    const double d = 25, viewZ = -d;
    const double projected = (zFin[2] * viewZ + zFin[3]) / (w[2] * viewZ), fromTerms = u0 + u1 / d;
    const bool pass = inf && close_to(t0, 0, 1e-9) && close_to(t1, 0.1, 1e-7) && fin &&
                      close_to(projected, fromTerms, 1e-6) && close_to(u0, -zFin[2], 1e-9) &&
                      close_to(u1, zFin[3], 1e-6);
    std::printf(
        "ace gate p1-depth: infinite t0=%.6g t1=%.6g; finite t0=%.6g t1=%.6g (depth at 25 m %.6g vs %.6g) -> %s\n", t0,
        t1, u0, u1, projected, fromTerms, pass ? "PASS" : "CHECK (terms off the projection)");
    check(pass, "depth terms: t0 = -P[2][2], t1 = P[3][2] from the z and w rows; the projection's own depth matches");
    // Control: a z row that isn't a multiple of w plus a constant (a skewed row) is refused, never guessed.
    const float zBad[4] = {0.3f, 0, 0, 0.1f};
    double b0 = 0, b1 = 0;
    const bool bad = mv::fg_depth_terms(zBad, w, b0, b1);
    std::printf("ace gate p1-depth control: skewed z row -> %s\n",
                bad ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!bad, "depth terms control: a z row with an x term is refused (no depth handed, no near plane assumed)");
    const int rows[3] = {40, 41, 43}, gap[3] = {40, 41, 44};
    check(mv::fg_z_row(rows) == 42 && mv::fg_z_row(gap) == -1,
          "depth terms: the z row is the one between y and w when they are two apart, else not known");
}

void pairing_checks() {
    // Ring of 3: frames 10, 11 (copied), 12 (copied ahead of the image). The focus image handed was drawn in 11.
    mv::FgTag ring[3];
    ring[0] = {true, 10, 4, false};
    ring[1] = {true, 11, 5, false};
    ring[2] = {true, 12, 6, false};
    int index = -1;
    const mv::FgWhy first = mv::fg_pick(ring, 3, 11, 4, index);
    const bool pass = first == mv::kFgFresh && index == 1;
    std::printf("ace gate p1-pairing: image frame 11 -> entry %d (frame %llu) %s -> %s\n", index,
                index >= 0 ? static_cast<unsigned long long>(ring[index].frame) : 0ull, mv::fg_why_name(first),
                pass ? "PASS" : "CHECK (not the image's frame, or not fresh)");
    check(pass, "pairing: the copy of the image's frame is handed fresh, not the newest");
    // Control: handed once, the same frame again is not fresh (no new frame since).
    const mv::FgWhy again = mv::fg_pick(ring, 3, 11, 5, index);
    std::printf("ace gate p1-pairing control: same frame again -> %s -> %s\n", mv::fg_why_name(again),
                again == mv::kFgFresh ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(again == mv::kFgHandedAlready, "pairing control: a frame handed already is not fresh again");
    const mv::FgWhy other = mv::fg_pick(ring, 3, 13, 6, index);
    check(other == mv::kFgOtherFrame && index == 2, "pairing: no copy of the image's frame: the newest, not fresh");
    const mv::FgWhy noImage = mv::fg_pick(ring, 3, 0, 0, index);
    check(noImage == mv::kFgNoImage && index == 2, "pairing: no focus image yet: not fresh");
    mv::FgTag none[3];
    check(mv::fg_pick(none, 3, 11, 0, index) == mv::kFgNoEntry && index == -1, "pairing: nothing copied: nothing");
    // A focus view whose history was reset (a box jump: its vectors don't end in the previous box) is never fresh.
    ring[1].reset = true;
    const mv::FgWhy reset = mv::fg_pick(ring, 3, 11, 4, index);
    std::printf("ace gate p1-reset: reset entry of the image's frame -> %s -> %s\n", mv::fg_why_name(reset),
                reset == mv::kFgReset ? "PASS" : "CHECK (a reset handed fresh)");
    check(reset == mv::kFgReset, "reset: a focus view's reset history is not fresh");
}

void base_checks() {
    check(mv::fg_default_base_x(1, 4152, 2076) == 2076 && mv::fg_default_base_x(0, 4152, 2076) == 0 &&
              mv::fg_default_base_x(1, 2076, 2076) == 0,
          "bases: the right eye at x = eye width in a double-wide texture, 0 in its own");
}

// The eyes' vectors under the game's own FSR (SQVFR_FOCUS_AA_GAME_FSR): ACE tells FSR UV vectors with its render size
// as the scale (1816, 1458): the copy for frame generation is made render px; every other arm the plain copy.
void scale_checks() {
    const float told[2] = {1816, 1458}, one[2] = {1, 1}, zero[2] = {0, 0};
    const mv::FgEyeScale fsr = mv::fg_eye_scale(true, told);
    const mv::FgEyeScale dlss = mv::fg_eye_scale(false, told);  // (no flag: the DLSS arm, whatever it says)
    const mv::FgEyeScale unit = mv::fg_eye_scale(true, one), bad = mv::fg_eye_scale(true, zero);
    const float uv[2] = {0.001f, -0.0005f};
    float px[2];
    mv::fg_scaled_value(uv, fsr.scale, px);
    const bool fsrOk = fsr.convert && fsr.scale[0] == 1816 && fsr.scale[1] == 1458 &&
                       std::fabs(px[0] - 1.816f) < 1e-4f && std::fabs(px[1] + 0.729f) < 1e-4f;
    const bool plain = !dlss.convert && !unit.convert && !bad.convert;
    const bool pass = fsrOk && plain;
    std::printf(
        "multiview gate framegen-eye-scale: game FSR told 1816,1458 convert=%d scale %g,%g (uv 0.001,-0.0005 -> "
        "%.3f,%.3f px); no flag convert=%d, told 1,1 convert=%d, told 0 convert=%d -> %s\n",
        fsr.convert ? 1 : 0, fsr.scale[0], fsr.scale[1], px[0], px[1], dlss.convert ? 1 : 0, unit.convert ? 1 : 0,
        bad.convert ? 1 : 0, pass ? "PASS" : "CHECK");
    check(pass, "eye scale: the game's FSR told scale converts its vectors, every other arm a plain copy");
    const mv::FgEyeScale before = mv::fg_eye_scale_before(true, told);
    std::printf(
        "multiview gate framegen-eye-scale control: the rule before (kept as documentation), game FSR told "
        "1816,1458: convert=%d -> %s\n",
        before.convert ? 1 : 0, before.convert ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
    check(!before.convert, "eye scale control: the rule before copied UV vectors as pixels");
    // Its frame delta: only the game's FSR's, and only 2-100 ms.
    const bool ms = mv::fg_frame_ms(true, 11.1f) == 11.1f && mv::fg_frame_ms(true, 0.0f) == 0 &&
                    mv::fg_frame_ms(true, 200.0f) == 0 && mv::fg_frame_ms(true, 1.0f) == 0 &&
                    mv::fg_frame_ms(false, 11.1f) == 0;
    std::printf("multiview gate framegen-frame-ms: 11.1 -> %g, 0 -> %g, 200 -> %g, 1 -> %g, no flag 11.1 -> %g -> %s\n",
                mv::fg_frame_ms(true, 11.1f), mv::fg_frame_ms(true, 0.0f), mv::fg_frame_ms(true, 200.0f),
                mv::fg_frame_ms(true, 1.0f), mv::fg_frame_ms(false, 11.1f), ms ? "PASS" : "CHECK");
    check(ms, "frame ms: the game's FSR frame delta handed only between 2 and 100 ms");
}

// The vector check's verdict: the eye's median vector against its focus view's (eye px) at the box's centre.
void vector_check_checks() {
    float r = 0;
    const float eye[2] = {6.0f, -2.0f}, same[2] = {6.3f, -1.9f};
    const float uv[2] = {6.0f / 1816, -2.0f / 1458};  // (the eye's vectors copied as UV: what the check must catch)
    const float flipped[2] = {-6.0f, 2.0f}, tiny[2] = {0.1f, 0.05f}, tiny2[2] = {0.05f, -0.1f};
    const bool pass = mv::fg_vector_verdict(eye, same, r) == mv::FgVectorVerdict::kPass;
    const float passRatio = r;
    const bool uvCheck = mv::fg_vector_verdict(uv, same, r) == mv::FgVectorVerdict::kCheck;
    const float uvRatio = r;
    const bool flipCheck = mv::fg_vector_verdict(flipped, same, r) == mv::FgVectorVerdict::kCheck;
    const bool still = mv::fg_vector_verdict(tiny, tiny2, r) == mv::FgVectorVerdict::kStill;
    // (a y sign error under a larger x motion: the dot product still agrees, each axis on its own doesn't)
    const float yFlipEye[2] = {6.0f, 1.0f}, yFlipFocus[2] = {6.0f, -1.0f};
    const bool yFlip = mv::fg_vector_verdict(yFlipEye, yFlipFocus, r) == mv::FgVectorVerdict::kCheck;
    // (a half float's decode, as the read-back has it: 1.0, -2.5, 0.000061 subnormal-ish)
    const bool half = mv::fg_half(0x3c00) == 1.0f && mv::fg_half(0xc100) == -2.5f &&
                      std::fabs(mv::fg_half(0x0400) - 6.1035e-5f) < 1e-8f && mv::fg_half(0) == 0.0f;
    const bool ok = pass && uvCheck && flipCheck && still && half && yFlip;
    std::printf(
        "multiview gate framegen-vector-check: eye 6,-2 vs focus 6.3,-1.9 PASS=%d (ratio %.3f); eye as UV CHECK=%d "
        "(ratio %.4f); flipped CHECK=%d; y flipped under x motion CHECK=%d; both under 0.25 px still=%d; half "
        "decode=%d -> %s\n",
        pass ? 1 : 0, passRatio, uvCheck ? 1 : 0, uvRatio, flipCheck ? 1 : 0, yFlip ? 1 : 0, still ? 1 : 0,
        half ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "vector check: render px agree, UV or a flipped sign disagree");
    // Control: a rule that only asks for the same direction (no ratio) takes UV vectors for good ones.
    const bool sameWay = uv[0] * same[0] + uv[1] * same[1] > 0;
    std::printf("multiview gate framegen-vector-check control: direction only, eye as UV accepted=%d -> %s\n",
                sameWay ? 1 : 0, sameWay ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
    check(sameWay, "vector check control: a direction-only rule accepts UV vectors (the ratio is what catches them)");
    const bool dotPasses = mv::fg_vector_verdict_dot(yFlipEye, yFlipFocus, r) == mv::FgVectorVerdict::kPass;
    std::printf(
        "multiview gate framegen-vector-check y-sign control: the dot-product rule on a y flip under x motion: "
        "PASS=%d -> %s\n",
        dotPasses ? 1 : 0, dotPasses ? "FAIL as it must" : "PASS (CHECK: the control should fail)");
    check(dotPasses, "vector check control: the dot-product rule hides a y sign error under x motion");
}

}  // namespace

// ---------------------------------------------------------------- [experiment] framegen_msaa_vectors on WARP
// The core's own path through its hooks (engine/multiview/msaa_vectors.cpp; recon: framegen/ace-msaa-vectors): a game
// MSAA resolve (the structure dxil::msaa_resolve_shape takes) recognised by the worker, recorded each frame on one
// thread (the depth filled before it) while another thread's list moves the depth room by barriers, both submitted late
// in one call, then the layer's xrEndFrame call. Gates: frames made and handed, their vectors right at each of our
// three list slots (the product's own root signature and heap at slots 1 and 2), no debug layer error; steady; frame
// generation off makes nothing; a game dispatch with an unbounded UAV range overwriting the depth after the resolve
// leaves the vectors right (our copy); the resolve's list not submitted by the frame's end, or submitted twice: no
// frame. Controls: a frame without its resolve isn't made; frame generation back on records again; our list reading
// the depth room itself gives wrong vectors.
namespace pf {

using Microsoft::WRL::ComPtr;
namespace fw = simqvfr::layer::framegen_paced::warp;

constexpr uint32_t kEye = 64, kAtlas = 2 * kEye;
// The depth room rests where ACE leaves it: readable by every shader (a resolve reads it without a barrier).
constexpr D3D12_RESOURCE_STATES kRest = static_cast<D3D12_RESOURCE_STATES>(
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
constexpr float kNear = 0.1f;
const float kTan[4] = {-1.0f, 0.9f, 0.85f, -1.0f};

struct D4 {
    double m[4][4] = {};
};
D4 mul(const D4& a, const D4& b) {
    D4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
D4 inverse(const D4& a) {
    double w[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) w[i][j] = j < 4 ? a.m[i][j] : (j - 4 == i ? 1 : 0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(w[r][c]) > std::fabs(w[p][c])) p = r;
        for (int j = 0; j < 8; ++j) std::swap(w[c][j], w[p][j]);
        const double d = w[c][c];
        for (int j = 0; j < 8; ++j) w[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = w[r][c];
                for (int j = 0; j < 8; ++j) w[r][j] -= f * w[c][j];
            }
    }
    D4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.m[i][j] = w[i][j + 4];
    return r;
}
mv::Mat4 f4(const D4& a) {
    mv::Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.r[i][j] = static_cast<float>(a.m[i][j]);
    return r;
}
// The camera of frame f: the car driving on and turning (yaw, metres), a row-vector view-projection, reversed
// infinite depth, NDC y up.
fw::Pose camera(int f) {
    const double yaw = 0.4 * f * 3.14159265358979 / 360;
    fw::Pose p;
    p.q[0] = 0, p.q[1] = static_cast<float>(std::sin(yaw)), p.q[2] = 0, p.q[3] = static_cast<float>(std::cos(yaw));
    p.p[0] = 0.01f * f, p.p[1] = 1.2f, p.p[2] = -0.2f * f;
    return p;
}
D4 view_projection(const fw::Pose& p) {
    float m[9];
    fw::pose_matrix(p, m);
    D4 c;
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) c.m[r][k] = m[k * 3 + r];
    c.m[3][0] = p.p[0], c.m[3][1] = p.p[1], c.m[3][2] = p.p[2], c.m[3][3] = 1;
    D4 pr;
    pr.m[0][0] = 2 / (kTan[1] - kTan[0]);
    pr.m[2][0] = (kTan[0] + kTan[1]) / (kTan[1] - kTan[0]);
    pr.m[1][1] = 2 / (kTan[2] - kTan[3]);
    pr.m[2][1] = (kTan[2] + kTan[3]) / (kTan[2] - kTan[3]);
    pr.m[2][3] = -1;
    pr.m[3][2] = kNear;
    return mul(inverse(c), pr);
}
float metres_at(uint32_t x, uint32_t y) {  // (the depth room, both eyes: 4-40 m by row and column)
    const float e = static_cast<float>(kEye);
    return 4.0f + 30.0f * static_cast<float>(y) / e + 6.0f * static_cast<float>(x % kEye) / e;
}
float half_to_float(uint16_t bits) {
    const uint32_t s = bits >> 15, ex = (bits >> 10) & 31, mt = bits & 1023;
    const float f = ex ? std::ldexp(static_cast<float>(mt | 1024), static_cast<int>(ex) - 25)
                       : std::ldexp(static_cast<float>(mt), -24);
    return s ? -f : f;
}

constexpr char kResolveCs[] = R"(
cbuffer Resolve : register(b0) {
    float2 atlasSize; float blend; float pad0;
    float4x4 inverseViewProj; float4x4 currentViewProj; float4x4 previousViewProj;
    float2 viewportOffset; float2 viewportSize;
};
Texture2DMS<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> history : register(t2);
RWTexture2D<float4> output : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (float(id.x) >= viewportSize.x || float(id.y) >= viewportSize.y) return;
    const uint2 px = uint2(float2(id.xy) + viewportOffset);
    float4 c = 0;
    [unroll] for (uint s = 0; s < 4; ++s) c += scene.Load(px, s);
    c *= 0.25;
    const float2 uv = (float2(id.xy) + 0.5) / viewportSize;
    const float4 w = mul(inverseViewProj, float4(uv.x * 2 - 1, (1 - uv.y) * 2 - 1, depth.Load(int3(px, 0)), 1));
    const float4 p = mul(previousViewProj, float4(w.xyz / w.w, 1));
    if (p.w > 1e-5) {
        const float2 q = float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5) * viewportSize + viewportOffset;
        c = lerp(c, history.Load(int3(q, 0)), blend);
    }
    output[px] = c;
})";

struct Game {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q, other;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    ComPtr<ID3D12InfoQueue> iq;
    ComPtr<ID3D12RootSignature> root, wipeRoot;
    ComPtr<ID3D12PipelineState> pso, wipePso;
    ComPtr<ID3D12Resource> scene, room, history, output, scratch, cb, up;
    ComPtr<ID3D12DescriptorHeap> heap;
    uint8_t* cbMapped = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFp{};
    ComPtr<ID3D12CommandAllocator> al[4];
    ComPtr<ID3D12GraphicsCommandList> l[4];  // 0 the resolve's, 1 the barrier thread's, 2 a list of the main thread's
    void wait() {
        q->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) Sleep(1);
    }
    int errors(const char* when) {
        int n = 0;
        if (!iq) return 0;
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &len);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                if (n < 4) std::printf("     debug layer (%s): %s\n", when, m->pDescription);
                ++n;
            }
        }
        iq->ClearStoredMessages();
        return n;
    }
    void reset(int i) {
        al[i]->Reset();
        l[i]->Reset(al[i].Get(), nullptr);
    }
    void barrier(int i, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {room.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        l[i]->ResourceBarrier(1, &x);
    }
};

// The depth room (2 mips, a room of the service) and its views at slots 1 (SRV) and 4 (UAV), filled once.
bool make_room(Game& g) {
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kAtlas, kEye, 1, 2, DXGI_FORMAT_R32_FLOAT, {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    g.room.Reset();
    if (FAILED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, kRest, nullptr, IID_PPV_ARGS(&g.room))))
        return false;
    const UINT step = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE c = g.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += step;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    g.dev->CreateShaderResourceView(g.room.Get(), &sv, c);
    c.ptr += 3ull * step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.dev->CreateUnorderedAccessView(g.room.Get(), nullptr, &uv, c);
    return true;
}

bool make(Game& g) {
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.dev))))
        return false;
    g.dev.As(&g.iq);
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.q));
    g.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.other));
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence));
    for (int i = 0; i < 4; ++i) {
        g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.al[i]));
        g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.al[i].Get(), nullptr, IID_PPV_ARGS(&g.l[i]));
        g.l[i]->Close();
    }
    if (!mv::session(g.dev.Get(), g.q.Get())) return false;
    mv::post_any_adapter(true);  // (stage 1 on WARP, as the service's tests run it)
    {  // the resolve's root signature: b0 a root CBV, one table t0-t2 u0
        D3D12_DESCRIPTOR_RANGE r[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
        D3D12_ROOT_PARAMETER p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable = {2, r};
        const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
            FAILED(g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              IID_PPV_ARGS(&g.root))))
            return false;
    }
    std::string err;
    for (const wchar_t* model : {L"cs_6_5", L"cs_6_0"}) {
        const std::vector<uint8_t> cs = simqvfr::dxil::compile_hlsl(kResolveCs, {L"-T", model, L"-E", L"main"}, &err);
        if (cs.empty()) continue;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g.root.Get();
        pd.CS = {cs.data(), cs.size()};
        if (SUCCEEDED(g.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso)))) break;
    }
    if (!g.pso) return std::printf("     the resolve didn't compile: %s\n", err.c_str()), false;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, upload{D3D12_HEAP_TYPE_UPLOAD};
    const auto tex = [&](DXGI_FORMAT fmt, UINT w, UINT16 mips, UINT samples, D3D12_RESOURCE_FLAGS fl,
                         D3D12_RESOURCE_STATES st, ComPtr<ID3D12Resource>& out) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, kEye, 1, mips, fmt, {samples, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN, fl};
        return SUCCEEDED(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out)));
    };
    const D3D12_RESOURCE_FLAGS rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (!tex(DXGI_FORMAT_R16G16B16A16_FLOAT, kAtlas, 1, 4, rt, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
             g.scene) ||
        !tex(DXGI_FORMAT_R32_FLOAT, kAtlas, 2, 1, rt | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRest, g.room) ||
        !tex(DXGI_FORMAT_R16G16B16A16_FLOAT, kAtlas, 1, 1, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g.history) ||
        !tex(DXGI_FORMAT_R16G16B16A16_FLOAT, kAtlas, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g.output) ||
        !tex(DXGI_FORMAT_R32_FLOAT, kEye, 1, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, g.scratch))
        return false;
    const auto buffer = [&](UINT64 bytes, ComPtr<ID3D12Resource>& out) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        return SUCCEEDED(g.dev->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &d,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)));
    };
    if (!buffer(4096, g.cb) || !buffer(65536, g.up)) return false;
    g.cb->Map(0, nullptr, reinterpret_cast<void**>(&g.cbMapped));
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap));
    const UINT step = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE c = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    g.dev->CreateShaderResourceView(g.scene.Get(), &sv, c);
    c.ptr += step;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    g.dev->CreateShaderResourceView(g.room.Get(), &sv, c);
    c.ptr += step;
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    g.dev->CreateShaderResourceView(g.history.Get(), &sv, c);
    c.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.dev->CreateUnorderedAccessView(g.output.Get(), nullptr, &uv, c);
    c.ptr += step;  // (slot 4: the depth room's mip 0 as a UAV, for the game's pass with an unbounded UAV range)
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    g.dev->CreateUnorderedAccessView(g.room.Get(), nullptr, &uv, c);
    {  // a game pass after the resolve writing the depth through an unbounded UAV range (its writes not all known)
        constexpr char kWipeCs[] = R"(
cbuffer K : register(b0) { uint idx; };
RWTexture2D<float> u[] : register(u0, space0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { u[idx][id.xy] = 0.001; })";
        D3D12_DESCRIPTOR_RANGE r{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT_MAX, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, 1};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable = {1, &r};
        const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, er;
        std::string e2;
        const std::vector<uint8_t> cs =
            simqvfr::dxil::compile_hlsl(kWipeCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &e2);
        if (cs.empty() || FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &er)) ||
            FAILED(g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              IID_PPV_ARGS(&g.wipeRoot))))
            return std::printf("     the wipe pass didn't compile: %s\n", e2.c_str()), false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g.wipeRoot.Get();
        pd.CS = {cs.data(), cs.size()};
        if (FAILED(g.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.wipePso)))) return false;
    }
    // The depth room's mip 0: near / metres (both eyes side by side).
    const D3D12_RESOURCE_DESC rd = g.room->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    g.dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
    uint8_t* m = nullptr;
    g.up->Map(0, nullptr, reinterpret_cast<void**>(&m));
    for (uint32_t y = 0; y < kEye; ++y)
        for (uint32_t x = 0; x < kAtlas; ++x) {
            const float d = kNear / metres_at(x, y);
            std::memcpy(m + y * fp.Footprint.RowPitch + x * 4, &d, 4);
        }
    g.up->Unmap(0, nullptr);
    g.depthFp = fp;
    g.reset(2);
    g.barrier(2, kRest, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{g.room.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, src{};
    src.pResource = g.up.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    g.l[2]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    g.barrier(2, D3D12_RESOURCE_STATE_COPY_DEST, kRest);
    g.l[2]->Close();
    ID3D12CommandList* lists[] = {g.l[2].Get()};
    g.q->ExecuteCommandLists(1, lists);
    g.wait();
    return true;
}

// One frame f as the game makes it: the resolve recorded on one thread, a list moving the depth room by barriers
// (PS -> COPY_SOURCE, a copy out, back) on another at the same time, both submitted late in one call; then the
// layer's end of frame (the poses), the GPU waited for, the next frame's geometry.
enum class Submit { kLate, kAfterEnd, kTwice };
void frame(Game& g, int f, bool wipe = false, Submit submit = Submit::kLate, int eyeCount = 2) {
    const D4 now = view_projection(camera(f)), was = view_projection(camera(f - 1)), inv = inverse(now);
    for (int e = 0; e < 2; ++e) {
        float r[16][4] = {};
        r[0][0] = static_cast<float>(kAtlas), r[0][1] = static_cast<float>(kEye);
        for (int k = 0; k < 4; ++k)
            for (int c = 0; c < 4; ++c) {
                r[1 + k][c] = static_cast<float>(inv.m[k][c]);
                r[5 + k][c] = static_cast<float>(now.m[k][c]);
                r[9 + k][c] = static_cast<float>(was.m[k][c]);
            }
        r[13][0] = static_cast<float>(e * kEye), r[13][2] = r[13][3] = static_cast<float>(kEye);
        std::memcpy(g.cbMapped + static_cast<size_t>((f % 2) * 2 + e) * 256, r, sizeof(r));
    }
    std::thread resolve([&] {
        g.reset(0);
        ID3D12DescriptorHeap* heaps[] = {g.heap.Get()};
        g.l[0]->SetDescriptorHeaps(1, heaps);
        // (the game's depth for this frame first, then its resolve reading it as it rests)
        g.barrier(0, kRest, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{g.room.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, src{};
        src.pResource = g.up.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = g.depthFp;
        g.l[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        g.barrier(0, D3D12_RESOURCE_STATE_COPY_DEST, kRest);
        g.l[0]->SetComputeRootSignature(g.root.Get());
        g.l[0]->SetPipelineState(g.pso.Get());
        for (int e = 0; e < eyeCount; ++e) {
            const UINT64 at = static_cast<UINT64>((f % 2) * 2 + e) * 256;
            g.l[0]->SetComputeRootConstantBufferView(0, g.cb->GetGPUVirtualAddress() + at);
            g.l[0]->SetComputeRootDescriptorTable(1, g.heap->GetGPUDescriptorHandleForHeapStart());
            g.l[0]->Dispatch(kEye / 8, kEye / 8, 1);
        }
        if (wipe) {  // (after the resolve: the depth overwritten through the unbounded range, far away)
            g.barrier(0, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            g.l[0]->SetComputeRootSignature(g.wipeRoot.Get());
            g.l[0]->SetPipelineState(g.wipePso.Get());
            g.l[0]->SetComputeRoot32BitConstant(0, 0, 0);
            D3D12_GPU_DESCRIPTOR_HANDLE h = g.heap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += 4ull * g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g.l[0]->SetComputeRootDescriptorTable(1, h);
            g.l[0]->Dispatch(kAtlas / 8, kEye / 8, 1);
            g.barrier(0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        }
        g.l[0]->Close();
    });
    std::thread mover([&] {
        g.reset(1);
        g.barrier(1, kRest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{g.scratch.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{g.room.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX box{0, 0, 0, kEye, kEye, 1};
        g.l[1]->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        g.barrier(1, D3D12_RESOURCE_STATE_COPY_SOURCE, kRest);
        g.l[1]->Close();
    });
    resolve.join();
    mover.join();
    ID3D12CommandList* lists[] = {g.l[0].Get(), g.l[1].Get()};
    if (submit == Submit::kAfterEnd)
        g.q->ExecuteCommandLists(1, lists + 1);
    else
        g.q->ExecuteCommandLists(2, lists);
    if (submit == Submit::kTwice) {  // (the resolve's list once more, after the first call ran)
        g.wait();
        g.q->ExecuteCommandLists(1, lists);
    }
    mv::MsaaVectorsEye eyes[2];
    for (int e = 0; e < 2; ++e) {
        const fw::Pose p = camera(f);
        std::memcpy(eyes[e].q, p.q, sizeof(p.q));
        std::memcpy(eyes[e].p, p.p, sizeof(p.p));
        std::memcpy(eyes[e].tan, kTan, sizeof(kTan));
    }
    mv::msaa_vectors_frame(eyes);
    if (submit == Submit::kAfterEnd) g.q->ExecuteCommandLists(1, lists);
    g.wait();
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
}

// The newest handed eye 0 vectors against the CPU's (the camera's, frame f against f - 1): the worst error in px.
double vectors_off(Game& g, int f) {
    mv::FramegenView v;
    if (!mv::framegen_entry_for_tests(0, v) || !v.motion || v.width != kEye) return 1e9;
    const D3D12_RESOURCE_DESC d = v.motion->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ComPtr<ID3D12Resource> back;
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    g.dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                   IID_PPV_ARGS(&back));
    g.reset(3);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {v.motion, 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.l[3]->ResourceBarrier(1, &b);
    const D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}},
        src{v.motion, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.l[3]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g.l[3]->ResourceBarrier(1, &b);
    g.l[3]->Close();
    ID3D12CommandList* lists[] = {g.l[3].Get()};
    g.q->ExecuteCommandLists(1, lists);
    g.wait();
    const mv::Mat4 inv = f4(inverse(view_projection(camera(f)))), prev = f4(view_projection(camera(f - 1)));
    uint8_t* m = nullptr;
    back->Map(0, nullptr, reinterpret_cast<void**>(&m));
    double worst = 0;
    for (uint32_t y = 0; y < kEye; ++y)
        for (uint32_t x = 0; x < kEye; ++x) {
            float cv[2], metres;
            const float w = static_cast<float>(kEye);
            mv::mvv_camera_vector(inv, prev, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, w, w,
                                  kNear / metres_at(x, y), true, cv, metres);
            const uint16_t* h = reinterpret_cast<const uint16_t*>(m + y * fp.Footprint.RowPitch) + x * 2;
            for (int c = 0; c < 2; ++c)
                worst = std::max(worst, std::fabs(half_to_float(h[c]) - cv[c]) - 0.002 * std::fabs(cv[c]));
        }
    back->Unmap(0, nullptr);
    return worst;
}

void preflight() {
    ComPtr<ID3D12Debug> debugLayer;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer))))
        debugLayer->EnableDebugLayer();
    else
        std::puts("note no D3D12 debug layer (Graphics Tools): the error counts below see nothing");
    mv::Options o;
    o.eyeW = o.eyeH = kEye;
    o.stages = mv::kStagePost;
    o.framegen = true;
    o.roomsExtra = true;
    if (!mv::early(o)) return check(false, "msaa vectors preflight: the service's hooks on");
    mv::set_msaa_vectors(true, 150, 1000, 300, 20);
    Game g;
    if (!make(g)) return check(false, "msaa vectors preflight: WARP, the session, the game's resolve and textures");
    // (the provider asks for focus_aa's trigger, which ACE's mod gives; this path needs neither: it stays off here, so
    // the game's submissions are ordered by framegen_msaa_vectors alone)
    mv::set_framegen_for_tests(true);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!mv::msaa_vectors_resolve_known_for_tests(g.pso.Get()) && std::chrono::steady_clock::now() < until)
        Sleep(20);
    const bool known = mv::msaa_vectors_resolve_known_for_tests(g.pso.Get());
    std::printf("msaa vectors gate preflight resolve: recognised by the worker=%d -> %s\n", known ? 1 : 0,
                known ? "PASS" : "CHECK");
    check(known, "msaa vectors preflight: the game's resolve recognised");
    if (!known) return;
    const int setupErrors = g.errors("setup");
    mv::Geometry geo;
    geo.box = 0.5;
    mv::frame_from(geo, 1.0, 0);
    // Frames until three handed frames were checked at each of our list slots (ours compile on a thread first).
    int f = 1, slotsChecked = 0;
    double worst = 0;
    uint64_t handedSeen = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
    while (slotsChecked != 7 && std::chrono::steady_clock::now() < deadline) {
        frame(g, f);
        const mv::MsaaVectorsTestCounts c = mv::msaa_vectors_counts_for_tests();
        if (c.handed > handedSeen) {
            handedSeen = c.handed;
            worst = std::max(worst, vectors_off(g, f));
            slotsChecked |= 1 << c.lastList;
        }
        ++f;
        if (!c.made) Sleep(10);
    }
    const mv::MsaaVectorsTestCounts c = mv::msaa_vectors_counts_for_tests();
    const int frameErrors = g.errors("frames");
    const bool made = c.made > 0 && c.handed >= 3 && slotsChecked == 7 && worst < 0.01 && !setupErrors && !frameErrors;
    std::printf(
        "msaa vectors gate preflight frames: frames %d, captures %llu, made %llu, handed %llu, held %llu, not made "
        "%llu (last: %s), proven %llu, list slots checked 0x%x, worst vector error %.4f px, jitter none %llu, debug "
        "layer errors %d+%d -> %s\n",
        f - 1, static_cast<unsigned long long>(c.captures), static_cast<unsigned long long>(c.made),
        static_cast<unsigned long long>(c.handed), static_cast<unsigned long long>(c.held),
        static_cast<unsigned long long>(c.notMade), c.lastNotMade ? c.lastNotMade : "none",
        static_cast<unsigned long long>(c.proven), slotsChecked, worst,
        static_cast<unsigned long long>(c.jitter[mv::kMvvJitterNone]), setupErrors, frameErrors,
        made ? "PASS" : "CHECK");
    std::printf("msaa vectors preflight: not made by reason: %s\n", c.notMadeReasons.c_str());
    check(made, "msaa vectors preflight: frames made, handed, right at list slots 0, 1 and 2");
    // Steady: after the first hand, every frame made and handed. Control: a frame without its resolve isn't made.
    {
        constexpr int kSteady = 20;
        const mv::MsaaVectorsTestCounts s0 = mv::msaa_vectors_counts_for_tests();
        for (int i = 0; i < kSteady; ++i) frame(g, f++);
        const mv::MsaaVectorsTestCounts s1 = mv::msaa_vectors_counts_for_tests();
        const bool steady = s1.made - s0.made == kSteady && s1.handed - s0.handed == kSteady &&
                            s1.notMade == s0.notMade && !g.errors("steady");
        std::printf("msaa vectors gate preflight steady: %d frames: made +%llu, handed +%llu, not made +%llu -> %s\n",
                    kSteady, static_cast<unsigned long long>(s1.made - s0.made),
                    static_cast<unsigned long long>(s1.handed - s0.handed),
                    static_cast<unsigned long long>(s1.notMade - s0.notMade), steady ? "PASS" : "CHECK");
        // (the game's resolve list recorded and never submitted: no rows of this frame)
        mv::MsaaVectorsEye eyes[2];
        for (int e = 0; e < 2; ++e) {
            const fw::Pose p = camera(f);
            std::memcpy(eyes[e].q, p.q, sizeof(p.q));
            std::memcpy(eyes[e].p, p.p, sizeof(p.p));
            std::memcpy(eyes[e].tan, kTan, sizeof(kTan));
        }
        mv::msaa_vectors_frame(eyes);
        g.wait();
        mv::Geometry geo2;
        geo2.box = 0.5;
        mv::frame_from(geo2, 1.0, 0);
        ++f;
        const mv::MsaaVectorsTestCounts s2 = mv::msaa_vectors_counts_for_tests();
        const bool refused = s2.made == s1.made && s2.notMade == s1.notMade + 1;
        std::printf("msaa vectors gate preflight steady control: a frame without its resolve: made +%llu (%s) -> %s\n",
                    static_cast<unsigned long long>(s2.made - s1.made), s2.lastNotMade ? s2.lastNotMade : "none",
                    refused ? "FAIL as it must" : "CHECK");
        check(steady && refused, "msaa vectors preflight: steady, every frame made and handed");
        for (int i = 0; i < 6; ++i) frame(g, f++);  // (a proof streak again)
    }
    // Frame generation off: nothing recorded or made. Control: back on, the resolve's rows are recorded again.
    mv::set_framegen_for_tests(false);
    const mv::MsaaVectorsTestCounts before = mv::msaa_vectors_counts_for_tests();
    for (int i = 0; i < 3; ++i) frame(g, f++);
    const mv::MsaaVectorsTestCounts off = mv::msaa_vectors_counts_for_tests();
    mv::set_framegen_for_tests(true);
    for (int i = 0; i < 3; ++i) frame(g, f++);
    const mv::MsaaVectorsTestCounts on = mv::msaa_vectors_counts_for_tests();
    const bool quiet = off.captures == before.captures && off.made == before.made && off.notMade == before.notMade;
    std::printf("msaa vectors gate framegen off: 3 frames: captures +%llu, made +%llu, not made +%llu -> %s\n",
                static_cast<unsigned long long>(off.captures - before.captures),
                static_cast<unsigned long long>(off.made - before.made),
                static_cast<unsigned long long>(off.notMade - before.notMade), quiet ? "PASS" : "CHECK");
    std::printf("msaa vectors gate framegen off control: back on, 3 frames: captures +%llu -> %s\n",
                static_cast<unsigned long long>(on.captures - off.captures),
                on.captures > off.captures ? "FAIL as it must" : "CHECK");
    check(quiet && on.captures > off.captures, "msaa vectors: frame generation off makes nothing");
    for (int i = 0; i < 6; ++i) frame(g, f++);  // (a proof streak again)
    g.errors("framegen off");
    // A game pass with an unbounded UAV range overwriting the depth after the resolve, in its list: our copy was taken
    // before it, the vectors stay right. Control: our list reading the depth room itself gets the overwritten depth.
    {
        double worstOff = 0;
        uint64_t handed = mv::msaa_vectors_counts_for_tests().handed;
        int checked = 0;
        for (int i = 0; i < 6; ++i) {
            frame(g, f, true);
            const mv::MsaaVectorsTestCounts c1 = mv::msaa_vectors_counts_for_tests();
            if (c1.handed > handed) worstOff = std::max(worstOff, vectors_off(g, f)), ++checked, handed = c1.handed;
            ++f;
        }
        const int we = g.errors("overwritten after the resolve");
        const bool right = checked >= 3 && worstOff < 0.01 && !we;
        std::printf(
            "msaa vectors gate overwritten after the resolve: %d handed frames checked, worst vector error %.4f px, "
            "debug layer errors %d -> %s\n",
            checked, worstOff, we, right ? "PASS" : "CHECK");
        mv::msaa_vectors_read_room_for_tests(true);
        double roomOff = 0;
        for (int i = 0; i < 4; ++i) {
            frame(g, f, true);
            const mv::MsaaVectorsTestCounts c1 = mv::msaa_vectors_counts_for_tests();
            if (c1.handed > handed) roomOff = std::max(roomOff, vectors_off(g, f)), handed = c1.handed;
            ++f;
        }
        mv::msaa_vectors_read_room_for_tests(false);
        std::printf(
            "msaa vectors gate overwritten after the resolve control: our list reading the depth room itself: worst "
            "vector error %.3f px -> %s\n",
            roomOff, roomOff > 0.5 ? "FAIL as it must" : "CHECK");
        check(right && roomOff > 0.5, "msaa vectors: a write of the depth after the resolve can't reach the vectors");
        for (int i = 0; i < 2; ++i) frame(g, f++);
    }
    // The resolve's list submitted after the frame's end, or twice before it: no frame (stale or doubled depth).
    {
        const mv::MsaaVectorsTestCounts a0 = mv::msaa_vectors_counts_for_tests();
        frame(g, f++, false, Submit::kAfterEnd);
        const mv::MsaaVectorsTestCounts a1 = mv::msaa_vectors_counts_for_tests();
        frame(g, f++, false, Submit::kTwice);
        const mv::MsaaVectorsTestCounts a2 = mv::msaa_vectors_counts_for_tests();
        for (int i = 0; i < 2; ++i) frame(g, f++);
        const mv::MsaaVectorsTestCounts a3 = mv::msaa_vectors_counts_for_tests();
        const int se = g.errors("submissions");
        const bool late = a1.made == a0.made && a1.lastNotMade && std::strstr(a1.lastNotMade, "not submitted by");
        const bool twice = a2.made == a1.made && a2.lastNotMade && std::strstr(a2.lastNotMade, "more than once");
        std::printf(
            "msaa vectors gate submissions: after the frame's end: made +%llu (%s); twice: made +%llu (%s); debug "
            "layer errors %d -> %s\n",
            static_cast<unsigned long long>(a1.made - a0.made), a1.lastNotMade ? a1.lastNotMade : "none",
            static_cast<unsigned long long>(a2.made - a1.made), a2.lastNotMade ? a2.lastNotMade : "none", se,
            late && twice && !se ? "PASS" : "CHECK");
        std::printf("msaa vectors gate submissions control: submitted once, in time: 2 frames made +%llu -> %s\n",
                    static_cast<unsigned long long>(a3.made - a2.made),
                    a3.made - a2.made == 2 ? "FAIL as it must" : "CHECK");
        check(late && twice && !se && a3.made - a2.made == 2,
              "msaa vectors: the resolve's list submitted late or twice makes no frame");
    }
    // One eye's resolve missing this frame: no frame (that eye's depth would be two frames old). Control: both eyes.
    {
        for (int i = 0; i < 2; ++i) frame(g, f++);
        const mv::MsaaVectorsTestCounts e0 = mv::msaa_vectors_counts_for_tests();
        frame(g, f++, false, Submit::kLate, 1);
        const mv::MsaaVectorsTestCounts e1 = mv::msaa_vectors_counts_for_tests();
        frame(g, f++);
        const mv::MsaaVectorsTestCounts e2 = mv::msaa_vectors_counts_for_tests();
        const bool refused = e1.made == e0.made && e1.lastNotMade && std::strstr(e1.lastNotMade, "both eyes");
        std::printf("msaa vectors gate one eye: its resolve alone: made +%llu (%s) -> %s\n",
                    static_cast<unsigned long long>(e1.made - e0.made), e1.lastNotMade ? e1.lastNotMade : "none",
                    refused ? "PASS" : "CHECK");
        std::printf("msaa vectors gate one eye control: both eyes again: made +%llu -> %s\n",
                    static_cast<unsigned long long>(e2.made - e1.made),
                    e2.made == e1.made + 1 ? "FAIL as it must" : "CHECK");
        check(refused && e2.made == e1.made + 1, "msaa vectors: a frame with one eye's resolve isn't made");
    }
    // The depth room released and made again (same size; the address may come back, its generation never does):
    // nothing of the old one used, no debug layer error; frames again from its copies. Control: the first frame after
    // the remake isn't made (the old room's copies aren't the new one's).
    {
        g.wait();
        const void* was = g.room.Get();
        if (!make_room(g)) return check(false, "msaa vectors: the depth room made again");
        const bool sameAddress = g.room.Get() == was;
        const mv::MsaaVectorsTestCounts r0 = mv::msaa_vectors_counts_for_tests();
        frame(g, f++);
        const mv::MsaaVectorsTestCounts r1 = mv::msaa_vectors_counts_for_tests();
        uint64_t handed = r1.handed;
        double worstOff = 0;
        int checked = 0;
        for (int i = 0; i < 8; ++i) {
            frame(g, f);
            const mv::MsaaVectorsTestCounts c1 = mv::msaa_vectors_counts_for_tests();
            if (c1.handed > handed) worstOff = std::max(worstOff, vectors_off(g, f)), ++checked, handed = c1.handed;
            ++f;
        }
        const int re = g.errors("the room made again");
        const bool again = checked >= 3 && worstOff < 0.01 && !re;
        std::printf(
            "msaa vectors gate room made again: same address=%d, %d handed frames checked after it, worst vector error "
            "%.4f px, debug layer errors %d -> %s\n",
            sameAddress ? 1 : 0, checked, worstOff, re, again ? "PASS" : "CHECK");
        std::printf("msaa vectors gate room made again control: the first frame after it: made +%llu (%s) -> %s\n",
                    static_cast<unsigned long long>(r1.made - r0.made), r1.lastNotMade ? r1.lastNotMade : "none",
                    r1.made == r0.made ? "FAIL as it must" : "CHECK");
        check(again && r1.made == r0.made, "msaa vectors: the depth room released and made again");
    }
    const mv::MsaaVectorsTestCounts last = mv::msaa_vectors_counts_for_tests();
    std::printf("msaa vectors preflight: not made by reason, since on: %s\n", last.notMadeReasons.c_str());
    g.wait();
}

}  // namespace pf

int SIM_QVFR_TEST_MAIN() {
    jitter_checks();
    depth_checks();
    pairing_checks();
    base_checks();
    scale_checks();
    vector_check_checks();
    pf::preflight();  // (last: the service's hooks stay on for the process)
    return test_result();
}
