// Offline check of ACC's API-level QVFR, R1 step 1 (games/acc/api_focus.h) on a WARP device: a two-eye depth prepass
// shaped like UE's (each draw both eyes, the eye from SV_InstanceID, View and InstancedView at slots 1 and 2, each eye
// squeezed into its half of one viewport with clip distances, reversed Z), through the real context hooks.
//   - The View buffers are copied as the game maps them; each eye's focus twin made; each prepass draw drawn again
//     into a depth twin at the focus pair's size, the game's targets, viewports and constant buffers put back.
//   - The depth gate after the prepass: the twin's depth against the eye's at the same points, both eyes in
//     agreement at offset 0,0.
//   - What the game draws next sees its own state (its depth target still bound, its viewport, its View buffers).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "engine/d3d11_section_timer.h"
#include "games/acc/api_focus.h"
#include "engine/gpu_marks.h"
#include "log.h"
#include "games/acc/focus_dlaa.h"
#include "games/acc/focus_view.h"
#include "games/acc/periphery_dlaa.h"

using Microsoft::WRL::ComPtr;
namespace fv = acc::focus_view;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors))) {
        std::printf("compile %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

// UE's row-vector matrices: mul(float4, M) with M as stored (row_major in the shader).
constexpr const char* kShaders = R"(
cbuffer Pad : register(b0) { float4 Unused; };
cbuffer View : register(b1) { row_major float4x4 TranslatedWorldToClip; float4 ViewRest[191]; float4 WidthShare; };
cbuffer InstancedView : register(b2) { row_major float4x4 InstancedTranslatedWorldToClip; float4 InstancedRest[191]; float4 InstancedWidthShare; };
static const float3 kPoints[9] = {
    float3(-400, -400, 10), float3(0, 400, 10), float3(400, -400, 10),  // a wall 10 m ahead, over the whole view (no sky)
    float3(-1, -1, 3), float3(-1, 1, 3), float3(1, 1, 3),             // a 2 m square 3 m ahead
    float3(-1, -1, 3), float3(1, 1, 3), float3(1, -1, 3) };
struct VOut { float4 pos : SV_Position; float2 clip : SV_ClipDistance0; nointerpolation float3 colour : COLOUR; };
VOut vs(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    VOut o;
    uint eye = instance % 2;
    float4 c = mul(float4(kPoints[vertex], 1), eye == 0 ? TranslatedWorldToClip : InstancedTranslatedWorldToClip);
    o.clip = float2(c.x + c.w, -c.x + c.w);
    float s = WidthShare.y;
    c.x = c.x * s / 2 + (eye == 0 ? -1 : 1) * (1 - s / 2) * c.w;
    o.pos = c;
    o.colour = vertex < 3 ? float3(0.2, 0.4, 0.6) : float3(0.9, 0.1, 0.3);
    return o;
}
float4 ps_post(float4 pos : SV_Position) : SV_Target { return 1; }
// UE's base pass, in short: three GBuffer targets, one of them from a screen-space input read at SV_Position (the
// decal buffers').
Texture2D<float4> ScreenInput : register(t0);
struct GBuffer { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; };
GBuffer ps_base(VOut i) {
    GBuffer g;
    g.a = float4(i.colour, 1);
    g.b = float4(i.colour.bgr, 0.5);
    g.c = ScreenInput.Load(int3(i.pos.xy, 0));
    return g;
}
// UE's velocity pass, in short: an object that moved since the last frame (it was 0.3 m left and 0.25 m down), its
// previous clip position through the View's PrevTranslatedWorldToClip (v91 = ViewRest[87]), the clip-space motion
// encoded as UE 4.26 does into ACC's RGBA16 UNORM (VELOCITY_ENCODE_DEPTH: the device depth's float bits in .zw).
float4 row(uint eye, uint i) { return eye == 0 ? ViewRest[87 + i] : InstancedRest[87 + i]; }
struct VelOut { float4 pos : SV_Position; float2 clip : SV_ClipDistance0; float4 cur : CUR; float4 prev : PREV; };
VelOut vs_velocity(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    VelOut o;
    uint eye = instance % 2;
    float3 p = kPoints[vertex];
    float4 c = mul(float4(p, 1), eye == 0 ? TranslatedWorldToClip : InstancedTranslatedWorldToClip);
    float3 q = p - float3(0.3, 0.25, 0);
    o.prev = q.x * row(eye, 0) + q.y * row(eye, 1) + q.z * row(eye, 2) + row(eye, 3);
    o.cur = c;
    o.clip = float2(c.x + c.w, -c.x + c.w);
    float s = WidthShare.y;
    c.x = c.x * s / 2 + (eye == 0 ? -1 : 1) * (1 - s / 2) * c.w;
    o.pos = c;
    return o;
}
// UE's per-eye passes, in short. A full-screen rectangle (DrawRectangleParameters: the rectangle relative to the
// viewport, the viewport's inverse size) adding a GBuffer target into scene colour, and a compute pass (the rectangle as integers,
// 8x8 groups) writing scene colour from a screen input: both carry the eye's geometry outside the View.
cbuffer DrawRect : register(b0) { float4 PosScaleBias; float4 InvTargetSize; };
float4 vs_rect(uint vertex : SV_VertexID) : SV_Position {
    float2 uv = float2(vertex == 1 ? 2 : 0, vertex == 2 ? 2 : 0);
    float2 px = PosScaleBias.zw + uv * PosScaleBias.xy;
    return float4(px.x * InvTargetSize.x * 2 - 1, 1 - px.y * InvTargetSize.y * 2, 0, 1);
}
Texture2D<float4> LightInput : register(t1);
// UE's volumetric fog, in short: a volume per eye written by a compute pass with the eye's View bound (one froxel
// per 8x8 pixels), read through the View's own factors (v140 here: 1 / (froxels x 8)) from SV_Position.
Texture3D<float4> Fog : register(t4);
SamplerState FogSampler : register(s0);
// UE's light grid (ForwardLightData): cells of 2^shift pixels of the view, a uint pair per cell (count, start).
Buffer<uint> LightGrid : register(t3);
cbuffer ForwardLight : register(b3) { uint4 FwdA; uint4 FwdB; uint4 FwdC; };  // .w cells | x, y, z | shift
float4 ps_light(float4 pos : SV_Position) : SV_Target {
    float4 c = LightInput.Load(int3(pos.xy, 0)) * 0.25;
    uint2 cell = min((uint2)(pos.xy - ViewRest[125].xy) >> FwdC.x, FwdB.xy - 1);
    c.a += LightGrid[(cell.y * FwdB.x + cell.x) * 2] * 1e-9;  // read, as UE's lighting reads it
    c.b = Fog.SampleLevel(FogSampler, float3((pos.xy - ViewRest[125].xy) * ViewRest[136].xy, 0.5), 0).r * 0.5;
    return c;
}
cbuffer FogBuild : register(b0) { float4 FogSize; };  // froxels x, y, z and the gradient's divisor
RWTexture3D<float4> FogOut : register(u0);
[numthreads(4, 4, 4)] void cs_fog(uint3 id : SV_DispatchThreadID) {
    if (any(id >= (uint3)FogSize.xyz))
        return;
    FogOut[id] = float4((id.x + id.y) / FogSize.w, 0, 0, 0);
}
cbuffer CsRect : register(b0) { uint4 RectXWH; };
Texture2D<float4> CsInput : register(t0);
RWTexture2D<float4> CsOutput : register(u0);
[numthreads(8, 8, 1)] void cs_light(uint3 id : SV_DispatchThreadID) {
    if (id.x >= RectXWH.y || id.y >= RectXWH.z)
        return;
    uint2 p = uint2(RectXWH.x + id.x, id.y);
    CsOutput[p] = CsInput.Load(int3(p, 0)) * 0.2;  // scene colour kept well below 1 (an 8-bit target saturates)
}
// UE's HZB, in short: built per eye after the prepass by compute with no View bound (the view's rectangle and its UV
// end in a parameter buffer), 2:1 from the eye depth into its own power-of-two-ish chain; read by a per-eye pass
// through the HZB's UV factor (view size / (2 x HZB size)), like UE's AO and SSR.
cbuffer HzbBuild : register(b0) { float4 HzbRect; float4 HzbUv; };  // (W, H, X, 0), (UV min, UV max, 0, 0)
Texture2D<float> HzbDepth : register(t0);
RWTexture2D<float> HzbOut : register(u0);
[numthreads(8, 8, 1)] void cs_hzb(uint3 id : SV_DispatchThreadID) {
    if (id.x * 2 >= (uint)HzbRect.x || id.y * 2 >= (uint)HzbRect.y)
        return;
    int2 p = int2(HzbRect.z + id.x * 2, id.y * 2);
    HzbOut[id.xy] = max(HzbDepth.Load(int3(p, 0)), HzbDepth.Load(int3(p + 1, 0)));
}
// UE's AO parameters as well: HZBRemapping (half the UV factor), the projection's x scale (InvTanHalfFov) and the
// noise texture's UV scale (the buffer's extent / 64), each of which must follow the focus view: against the View's
// own projection and buffer size the last two give 1 in the eye and in a focus view whose parameters were mapped.
cbuffer HzbUse : register(b0) {
    float4 UsePosScaleBias; float4 UseInvTargetSize;
    float4 HzbFactor;  // (W/2HZB, H/2HZB, X, W)
    float4 HzbRemap;   // (W/4HZB, -H/4HZB, the projection's x scale, 0)
    float4 HzbNoise;   // (BW/64, BH/64, 0, 0)
    float4 ForeignRule;  // screen position to UV into a texture with no twin (SSR's previous-frame colour): (0.4, -0.3, 0.4, 0.3)
};
Texture2D<float> Foreign : register(t3);
Texture2D<float> Hzb : register(t2);
struct HzbUseOut { float4 scene : SV_Target0; float4 stage : SV_Target1; };
HzbUseOut ps_hzb(float4 pos : SV_Position) {
    float2 uv = float2((pos.x - HzbFactor.z) / HzbFactor.w, pos.y / UsePosScaleBias.y);
    float2 factor = float2(HzbRemap.x * 2, HzbFactor.y);
    float scale = HzbRemap.z / ViewRest[28].x * HzbNoise.x * 64 / ViewRest[128].x * HzbNoise.y * 64 / ViewRest[128].y;
    HzbUseOut o;
    o.scene = float4(Hzb.Load(int3(uv * factor * 100, 0)) * 0.5 * scale, 0, 0, 0);  // square 0.17, wall 0.05: above the gate's tolerance
    // The eye's own texture read where the focus pixel falls in the eye (the rule taken through the clip remap).
    float2 ndc = (pos.xy - ViewRest[125].xy) / ViewRest[126].xy * float2(2, -2) + float2(-1, 1);
    o.scene.g = Foreign.Load(int3((ndc * ForeignRule.xy + ForeignRule.zw) * 16, 0)) * 0.2;
    o.stage = o.scene;  // a target of its own as well (UE's AO target): the stage gate's
    return o;
}
// UE's deferred decals and ACC's AO volumes, in short: geometry drawn with a box -> clip matrix of its own and shaded
// from SV_Position through a pixel -> box matrix of its own, both made by the game from the eye's projection and
// pixels, outside the View (capture acc_artefact_frame4578, 2026-11-23).
cbuffer BoxVs : register(b0) { float4 BoxOther[4]; row_major float4x4 BoxToClip; };
float4 vs_box(uint vertex : SV_VertexID) : SV_Position {
    float3 p = float3(vertex == 2 ? 9 : -3, vertex == 1 ? 9 : -3, 0);  // over the whole view, in the box's own space
    return mul(float4(p, 1), BoxToClip);
}
cbuffer BoxPs : register(b0) { row_major float4x4 SvToBox; float4 BoxParams; };
float4 ps_box(float4 pos : SV_Position) : SV_Target {
    float4 q = mul(float4(pos.xyz, 1), SvToBox);
    float2 local = q.xy / q.w;
    return 0.5 + 0.1 * local.x + 0.1 * local.y;  // the box's own coordinates: the same at the same scene point
}
// UE's screen-space reflections, in short: a full-screen pass into a 16-bit float target of its own, with the eye's
// HZB and a texture taller than the eye targets among its inputs. A gradient across the eye: the eye's image resampled
// into the focus view agrees with the eye at the same points only if the two views' geometry is right.
float4 ps_trace(float4 pos : SV_Position) : SV_Target {
    float2 uv = (pos.xy - ViewRest[125].xy) / ViewRest[126].xy;
    return float4(0.2 + 0.6 * uv.x, 0.2 + 0.6 * uv.y, 0.5, 1);
}
// ACC's post chain, in short, per eye: the scene colour upscaled to the eye's output size into the corner of a wider
// texture (ACC's DLSS: 3462x2781 to 5190x4168 of 6928x4168), a half-size bloom from it (the eye over the same share
// of its texture), and the tone mapper over the eye's whole output rectangle of the pair, UE's DrawRectangle at b1
// and the bilinear clamps ((size - 0.5) / texture) in its own parameters.
cbuffer PostRect : register(b1) { float4 PostPosScaleBias; float4 PostUvScaleBias; float4 PostInvSizes; };
cbuffer ToneParams : register(b0) { float4 ToneClamp; };  // the colour's UV maximum, the bloom's
struct PostOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 screen : TEXCOORD1; };
PostOut vs_post_rect(uint vertex : SV_VertexID) {
    float2 c = float2(vertex == 1 ? 2 : 0, vertex == 2 ? 2 : 0);
    PostOut o;
    float2 px = PostPosScaleBias.zw + c * PostPosScaleBias.xy;
    o.pos = float4(px * PostInvSizes.xy * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = (PostUvScaleBias.zw + c * PostUvScaleBias.xy) * PostInvSizes.zw;
    o.screen = o.pos.xy;  // the view's own screen position: UE's tone mapper makes its vignette from it
    return o;
}
Texture2D<float4> PostColour : register(t0);
Texture2D<float4> PostBloom : register(t1);
SamplerState PostSampler : register(s0);
float4 ps_upscale(PostOut i) : SV_Target { return PostColour.SampleLevel(PostSampler, i.uv, 0); }
float4 ps_bloom(PostOut i) : SV_Target { return PostColour.SampleLevel(PostSampler, i.uv, 0) * 0.5; }
float4 ps_tone(PostOut i) : SV_Target {
    float3 c = PostColour.SampleLevel(PostSampler, min(i.uv, ToneClamp.xy), 0).rgb +
               PostBloom.SampleLevel(PostSampler, min(i.uv, ToneClamp.zw), 0).rgb * 0.5;
    c *= 1 - 0.35 * dot(i.screen, i.screen);  // a vignette over the eye (ACC has one in VR: 2026-11-15 12:20)
    float2 view = i.uv / ToneClamp.xy * 2 - 1;  // ... and a second one from the colour's UV, as a pass might
    c *= 1 - 0.2 * dot(view, view);
    return float4(c / (1 + c), 1);
}
float4 ps_velocity(VelOut i) : SV_Target {
    float2 v = i.cur.xy / i.cur.w - i.prev.xy / i.prev.w;
    uint z = asuint(i.pos.z);
    return float4(v * (0.499f * 0.5f) + 32767.0f / 65535.0f,
                  saturate(float((z >> 16) & 0xFFFF) / 65535.0f + 0.1f / 65535.0f),
                  saturate(float(z & 0xFFFF) / 65535.0f + 0.1f / 65535.0f));
}
)";

// A minimal View: camera at the origin looking down +z (TranslatedWorldToView = identity), the eye's projection, the
// fields focus_view reads, the width share at v195.
void fill_view(float* f, int floats, double ox, float rectX, float w, float h, float bw, float bh, float share) {
    std::memset(f, 0, floats * 4);
    fv::detail::M4 p;
    p.m[0][0] = 0.8;
    p.m[1][1] = 1.0;
    p.m[2][0] = ox;
    p.m[2][3] = 1;
    p.m[3][2] = 1.0;  // reversed Z, near 1 m
    fv::detail::M4 inv;
    fv::detail::invert(p, inv);
    fv::detail::M4 id;
    for (int i = 0; i < 4; ++i)
        id.m[i][i] = 1;
    for (const int v : {fv::kTranslatedWorldToClip, fv::kWorldToClip, fv::kViewToClip, fv::kViewToClipNoAA,
                        fv::kPrevProjection, fv::kPrevViewProj, fv::kPrevViewRotationProj, fv::kPrevViewToClip,
                        fv::kPrevTranslatedWorldToClip})
        fv::detail::store(f, v, p);
    for (const int v : {fv::kClipToWorld, fv::kClipToView, fv::kClipToTranslatedWorld, fv::kPrevClipToView, fv::kPrevInvViewProj})
        fv::detail::store(f, v, inv);
    fv::detail::store(f, fv::kClipToPrevClip, id);
    fv::detail::set4(f, fv::kViewRectMin, rectX, 0, 0, 0);
    fv::detail::set4(f, fv::kViewSizeAndInvSize, w, h, 1 / w, 1 / h);
    fv::detail::set4(f, fv::kBufferSizeAndInvSize, bw, bh, 1 / bw, 1 / bh);
    fv::detail::set4(f, 140, 1 / (std::ceil(w / 8) * 8), 1 / (std::ceil(h / 8) * 8), 0, 0);  // the fog factors
    f[195 * 4 + 1] = share;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    {  // ACC's periphery at DLAA: NGX's optimal render size answered as the output (periphery_dlaa.h)
        unsigned rw = 1039, rh = 834;
        acc::periphery_dlaa_answer(true, 1557, 1250, rw, rh, 2);
        check(rw == 1555 && rh == 1248, "periphery DLAA mode 2: render one part in a thousand under the output");
        rw = 1039, rh = 834;
        acc::periphery_dlaa_answer(true, 1557, 1250, rw, rh, 1);
        check(rw == 1557 && rh == 1250, "periphery DLAA mode 1: render = output");
        rw = 1039, rh = 834;
        acc::periphery_dlaa_answer(false, 1557, 1250, rw, rh);
        check(rw == 1039 && rh == 834, "periphery DLAA off: NGX's own answer");
        rw = 0, rh = 0;
        acc::periphery_dlaa_answer(true, 1557, 1250, rw, rh);
        check(rw == 0 && rh == 0, "periphery DLAA: a mode NGX doesn't offer stays unoffered");
    }
    {  // The value map at every room size a player's settings make (2026-11-28 run at 250% x 30%: ACC's room at exactly
       // 200% made the post chain's H/BH 0.5 and H/2BH 0.25, which single values never map; the focus view's tonemap read
       // the top half of its input). Each eye float2 UE writes (UV scale, screen rule, inverse size, size) must reach the
       // focus view's value at every periphery, box, density and room, ACC's DLSS on (room at most 2x) and off (4x).
        const int nativeW = 2900, nativeH = 2800;
        int cases = 0, bad = 0;
        char line[256];
        for (const double maxFactor : {2.0, 4.0})
            for (const double p : {0.20, 0.25, 0.30, 0.40, 0.50, 0.70, 1.00})
                for (const double box : {0.10, 0.25, 0.31, 0.40, 0.80})
                    for (const double d : {1.0, 1.5, 2.0, 2.5, 3.0, 4.0}) {
                        acc::ApiFocusTestGeometry g;
                        g.eyeW = static_cast<int>(std::lround(nativeW * p));
                        g.eyeH = static_cast<int>(std::lround(nativeH * p));
                        g.eyeX1 = g.eyeW;
                        const double f = std::min(maxFactor, std::max(1.0, std::ceil(std::max(1.0 + 1.05 * box * d / p + 0.01,
                                                                                              1.05 * box * d / p) * 100) / 100));
                        g.bufferW = static_cast<int>(std::floor((2.0 * g.eyeW + 2) * f));
                        g.bufferH = static_cast<int>(std::floor(g.eyeH * f));
                        g.focusW = std::min(8190, 4 * static_cast<int>(std::lround((nativeW * box * d - 2) / 4.0)) + 2);
                        g.focusH = std::min(8190, static_cast<int>(std::lround(nativeH * box * d)));
                        const double w = g.eyeW, h = g.eyeH, bw = g.bufferW, bh = g.bufferH, fw = g.focusW, fh = g.focusH;
                        const double fbw = 2 * fw + 4, fbh = (g.focusH + 15) / 16 * 16;  // (the pair, its gap, 2 px: pair_buffer_width)
                        const struct { const char* name; double ex, ey, fx, fy; } forms[] = {
                            {"UV scale", w / bw, h / bh, fw / fbw, fh / fbh},
                            {"screen rule", w / (2 * bw), -h / (2 * bh), fw / (2 * fbw), -fh / (2 * fbh)},
                            {"inverse size", 1 / w, 1 / h, 1 / fw, 1 / fh},
                            {"size", w, h, fw, fh},
                        };
                        for (const auto& fm : forms) {
                            ++cases;
                            float ox = 0, oy = 0;
                            const bool mapped = acc::api_focus_test_map_float2(g, static_cast<float>(fm.ex), static_cast<float>(fm.ey), ox, oy);
                            (void)mapped;  // (a value the focus view shares with the eye stays as it is: right too)
                            const bool right = std::fabs(ox - fm.fx) <= 1e-4 * std::fabs(fm.fx) &&
                                               std::fabs(oy - fm.fy) <= 1e-4 * std::fabs(fm.fy);
                            if (!right && bad++ < 12) {
                                std::snprintf(line, sizeof(line), "periphery %.0f%%, box %.0f%%, density %.0f%%, room %.2f: %s "
                                              "(%.6g, %.6g) -> (%.6g, %.6g), want (%.6g, %.6g)", p * 100, box * 100, d * 100, f,
                                              fm.name, fm.ex, fm.ey, ox, oy, fm.fx, fm.fy);
                                std::printf("     %s\n", line);
                            }
                        }
                    }
        std::snprintf(line, sizeof(line), "the value map takes every eye UV scale, screen rule, inverse size and size to the "
                      "focus view's at every setting and room (%d of %d)", cases - bad, cases);
        check(bad == 0, line);
        // The cut at every room: ACC's View (the output x the room) drawn at the output's size in the same targets. The
        // eye's float2s go to the cut's, the targets' own stay.
        cases = 0;
        bad = 0;
        for (const double p : {0.20, 0.25, 0.30, 0.40, 0.50, 0.70, 1.00})
            for (const double f : {1.10, 1.33, 1.50, 1.80, 2.00, 2.50, 3.00, 4.00}) {
                acc::ApiFocusTestGeometry g;
                g.cut = true;
                g.focusW = static_cast<int>(std::lround(nativeW * p));
                g.focusH = static_cast<int>(std::lround(nativeH * p));
                g.eyeW = static_cast<int>(std::lround(g.focusW * f));
                g.eyeH = static_cast<int>(std::lround(g.focusH * f));
                g.eyeX1 = g.eyeW + 2;
                g.bufferW = 2 * g.eyeW + 4;
                g.bufferH = (g.eyeH + 7) / 8 * 8;
                const double w = g.eyeW, h = g.eyeH, bw = g.bufferW, bh = g.bufferH, cw = g.focusW, ch = g.focusH;
                const struct { const char* name; double ex, ey, fx, fy; } forms[] = {
                    {"UV scale", w / bw, h / bh, cw / bw, ch / bh},
                    {"inverse size", 1 / w, 1 / h, 1 / cw, 1 / ch},
                    {"size", w, h, cw, ch},
                    {"targets' size (kept)", bw, bh, bw, bh},
                    {"targets' inverse size (kept)", 1 / bw, 1 / bh, 1 / bw, 1 / bh},
                };
                for (const auto& fm : forms) {
                    ++cases;
                    float ox = 0, oy = 0;
                    acc::api_focus_test_map_float2(g, static_cast<float>(fm.ex), static_cast<float>(fm.ey), ox, oy);
                    const bool right = std::fabs(ox - fm.fx) <= 1e-4 * std::fabs(fm.fx) && std::fabs(oy - fm.fy) <= 1e-4 * std::fabs(fm.fy);
                    if (!right && bad++ < 12) {
                        std::snprintf(line, sizeof(line), "the cut, periphery %.0f%%, room %.2f: %s (%.6g, %.6g) -> (%.6g, %.6g), "
                                      "want (%.6g, %.6g)", p * 100, f, fm.name, fm.ex, fm.ey, ox, oy, fm.fx, fm.fy);
                        std::printf("     %s\n", line);
                    }
                }
            }
        std::snprintf(line, sizeof(line), "the cut's value map: the eye's float2s to the cut's, the targets' kept, at every "
                      "periphery and room (%d of %d)", cases - bad, cases);
        check(bad == 0, line);
    }
    {  // ACC_MAP_DUMP=1: the post chain's value maps at the 250% x 30% (ran) and 300% x 30% (GPU stopped) runs' sizes
        char* dumpEnv = nullptr;
        size_t dumpLen = 0;
        const bool dumpMaps = _dupenv_s(&dumpEnv, &dumpLen, "ACC_MAP_DUMP") == 0 && dumpEnv;
        std::free(dumpEnv);
        if (dumpMaps)
            for (const int fw : {2594, 3114}) {
                acc::ApiFocusTestGeometry g;
                g.eyeW = 1557;
                g.eyeH = 1250;
                g.eyeX1 = 1557;
                g.bufferW = 6232;
                g.bufferH = 2500;
                g.focusW = fw;
                g.focusH = fw == 2594 ? 2083 : 2500;
                float ox, oy;
                acc::api_focus_test_map_float2(g, 1557, 1250, ox, oy);
                const acc::ApiFocusTestMap& m = acc::api_focus_test_last_map();
                std::printf("MAP focus %dx%d: %zu entries, %zu pixels, %zu ambiguous\n", g.focusW, g.focusH, m.entries.size(),
                            m.pixels.size(), m.ambiguous.size());
                for (const auto& [e, f] : m.entries)
                    std::printf("MAP %d E %.9g -> %.9g (x%.4f)\n", fw, e, f, f / e);
                for (const auto& [e, f] : m.pixels)
                    std::printf("MAP %d P %.9g -> %.9g (x%.4f)\n", fw, e, f, f / e);
                for (const double v : m.ambiguous)
                    std::printf("MAP %d A %.9g\n", fw, v);
            }
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // every line out before anything that could stop the program
    const std::filesystem::file_time_type testStart = std::filesystem::file_time_type::clock::now();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        std::printf("FAIL no WARP device\n");
        return 1;
    }
    acc::ApiFocusConfig config;
    config.on = true;
    config.box = 0.5;
    config.density = 1.0;
    config.gateFirst = 2;
    config.gateEvery = 1;
    config.gateSamples = 2;
    config.dlaaEvaluate = false;
    config.gpuMarks = true;  // (the marks through the real hooks: checked after the composed frames)
    config.gaze = true;  // the focus views' DLAA inputs only: NGX needs an RTX GPU
    config.traceHybrid = false;  // rounds 0 and 1: the eye's image alone (the test's tracing pass has no coverage channel)
    check(acc::api_focus_start(device.Get(), config), "started on the device's immediate context");

    // The eyes: 128x96 each, side by side with UE's 2 px between, in a 260x99 target (UE's 6928x2784 shape).
    const float w = 128, h = 96, bw = 2 * w + 4, bh = h + 3, share = static_cast<float>(2 * w / (2 * w + 2));
    const ComPtr<ID3DBlob> vsCode = compile(kShaders, "vs", "vs_5_0"), psCode = compile(kShaders, "ps_post", "ps_5_0"),
                           baseCode = compile(kShaders, "ps_base", "ps_5_0"),
                           velVsCode = compile(kShaders, "vs_velocity", "vs_5_0"),
                           velPsCode = compile(kShaders, "ps_velocity", "ps_5_0");
    if (!vsCode || !psCode || !baseCode || !velVsCode || !velPsCode)
        return 1;
    const ComPtr<ID3DBlob> rectVsCode = compile(kShaders, "vs_rect", "vs_5_0"),
                           lightPsCode = compile(kShaders, "ps_light", "ps_5_0"),
                           lightCsCode = compile(kShaders, "cs_light", "cs_5_0");
    if (!rectVsCode || !lightPsCode || !lightCsCode)
        return 1;
    const ComPtr<ID3DBlob> hzbCsCode = compile(kShaders, "cs_hzb", "cs_5_0"), hzbPsCode = compile(kShaders, "ps_hzb", "ps_5_0");
    if (!hzbCsCode || !hzbPsCode)
        return 1;
    ComPtr<ID3D11ComputeShader> hzbCs;
    ComPtr<ID3D11PixelShader> hzbPs;
    // The post chain: an upscaled colour 1.5x the eye in a wider texture, a half-size bloom, the pair's final image.
    const float wout = 1.5f * 128, houtPx = 1.5f * 96, cw = 260, ch = houtPx + 2;  // a little taller, as UE rounds it (ACC 2026-11-23)
    ComPtr<ID3D11VertexShader> postVs;
    ComPtr<ID3D11PixelShader> upscalePs, bloomPs, tonePs;
    ComPtr<ID3D11Texture2D> upTex, bloomTex, finalTex;
    ComPtr<ID3D11RenderTargetView> upRtv, bloomRtv, finalRtv;
    ComPtr<ID3D11ShaderResourceView> upSrv, bloomSrv;
    ComPtr<ID3D11Buffer> postRect, toneParams;
    {
        const ComPtr<ID3DBlob> a = compile(kShaders, "vs_post_rect", "vs_5_0"), b = compile(kShaders, "ps_upscale", "ps_5_0"),
                               c = compile(kShaders, "ps_bloom", "ps_5_0"), e = compile(kShaders, "ps_tone", "ps_5_0");
        if (!a || !b || !c || !e)
            return 1;
        device->CreateVertexShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &postVs);
        device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &upscalePs);
        device->CreatePixelShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &bloomPs);
        device->CreatePixelShader(e->GetBufferPointer(), e->GetBufferSize(), nullptr, &tonePs);
        D3D11_TEXTURE2D_DESC pd2 = {static_cast<UINT>(cw), static_cast<UINT>(ch), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                                    D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        device->CreateTexture2D(&pd2, nullptr, &upTex);
        device->CreateRenderTargetView(upTex.Get(), nullptr, &upRtv);
        device->CreateShaderResourceView(upTex.Get(), nullptr, &upSrv);
        pd2.Width /= 2;
        pd2.Height /= 2;
        device->CreateTexture2D(&pd2, nullptr, &bloomTex);
        device->CreateRenderTargetView(bloomTex.Get(), nullptr, &bloomRtv);
        device->CreateShaderResourceView(bloomTex.Get(), nullptr, &bloomSrv);
        pd2.Width = static_cast<UINT>(2 * wout);
        pd2.Height = static_cast<UINT>(houtPx);
        pd2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        device->CreateTexture2D(&pd2, nullptr, &finalTex);
        device->CreateRenderTargetView(finalTex.Get(), nullptr, &finalRtv);
        const D3D11_BUFFER_DESC cbd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        device->CreateBuffer(&cbd, nullptr, &postRect);
        device->CreateBuffer(&cbd, nullptr, &toneParams);
    }
    device->CreateComputeShader(hzbCsCode->GetBufferPointer(), hzbCsCode->GetBufferSize(), nullptr, &hzbCs);
    device->CreatePixelShader(hzbPsCode->GetBufferPointer(), hzbPsCode->GetBufferSize(), nullptr, &hzbPs);
    ComPtr<ID3D11VertexShader> rectVs;
    ComPtr<ID3D11PixelShader> lightPs;
    ComPtr<ID3D11ComputeShader> lightCs;
    device->CreateVertexShader(rectVsCode->GetBufferPointer(), rectVsCode->GetBufferSize(), nullptr, &rectVs);
    device->CreatePixelShader(lightPsCode->GetBufferPointer(), lightPsCode->GetBufferSize(), nullptr, &lightPs);
    device->CreateComputeShader(lightCsCode->GetBufferPointer(), lightCsCode->GetBufferSize(), nullptr, &lightCs);
    ComPtr<ID3D11VertexShader> velVs;
    ComPtr<ID3D11PixelShader> velPs;
    device->CreateVertexShader(velVsCode->GetBufferPointer(), velVsCode->GetBufferSize(), nullptr, &velVs);
    device->CreatePixelShader(velPsCode->GetBufferPointer(), velPsCode->GetBufferSize(), nullptr, &velPs);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps, psBase;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);
    device->CreatePixelShader(baseCode->GetBufferPointer(), baseCode->GetBufferSize(), nullptr, &psBase);
    D3D11_BUFFER_DESC bd = {8192, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> view, instanced, pad, reflectionView, halfView, halfInstanced;
    device->CreateBuffer(&bd, nullptr, &view);
    device->CreateBuffer(&bd, nullptr, &reflectionView);
    device->CreateBuffer(&bd, nullptr, &halfView);
    bd.ByteWidth = 4096;
    device->CreateBuffer(&bd, nullptr, &instanced);
    device->CreateBuffer(&bd, nullptr, &halfInstanced);
    bd.ByteWidth = 256;
    device->CreateBuffer(&bd, nullptr, &pad);
    D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(bw), static_cast<UINT>(bh), 1, 1, DXGI_FORMAT_R32_TYPELESS, {1, 0},
                               D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> depth;
    device->CreateTexture2D(&td, nullptr, &depth);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
    // The half-size pair's depth (ACC draws two-eye at half size too: 64x48 eyes in a 132x51 target here).
    D3D11_TEXTURE2D_DESC hd = td;
    hd.Width = 132;
    hd.Height = 51;
    ComPtr<ID3D11Texture2D> halfTex;
    device->CreateTexture2D(&hd, nullptr, &halfTex);
    ComPtr<ID3D11DepthStencilView> halfDsv;
    device->CreateDepthStencilView(halfTex.Get(), &dd, &halfDsv);
    // A shadow map's depth target (another size): its two-eye-looking draws aren't the eyes' and aren't drawn again.
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Width = sd.Height = 64;
    ComPtr<ID3D11Texture2D> shadowTex;
    device->CreateTexture2D(&sd, nullptr, &shadowTex);
    ComPtr<ID3D11DepthStencilView> shadowDsv;
    device->CreateDepthStencilView(shadowTex.Get(), &dd, &shadowDsv);
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    // The base pass's GBuffer: three colour targets on the eye depth (target 0 is scene colour: the per-eye passes
    // light into it, by draws and by compute).
    ComPtr<ID3D11Texture2D> gbuffer[3];
    ComPtr<ID3D11RenderTargetView> rtv[3];
    ComPtr<ID3D11ShaderResourceView> gbufferSrv[3];
    ComPtr<ID3D11UnorderedAccessView> sceneUav;
    {
        D3D11_TEXTURE2D_DESC gd = td;
        gd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        for (int i = 0; i < 3; ++i) {
            device->CreateTexture2D(&gd, nullptr, &gbuffer[i]);
            device->CreateRenderTargetView(gbuffer[i].Get(), nullptr, &rtv[i]);
            device->CreateShaderResourceView(gbuffer[i].Get(), nullptr, &gbufferSrv[i]);
        }
        device->CreateUnorderedAccessView(gbuffer[0].Get(), nullptr, &sceneUav);
    }
    // A target of the HZB-reading pass's own (UE's AO target), cleared each frame: the stage gate's.
    ComPtr<ID3D11Texture2D> stageTex;
    ComPtr<ID3D11RenderTargetView> stageRtv;
    device->CreateTexture2D(&td, nullptr, &stageTex);
    device->CreateRenderTargetView(stageTex.Get(), nullptr, &stageRtv);
    // A target of the box draw's own (ACC's AO volumes go into its AO target), and that draw's shaders and parameters.
    ComPtr<ID3D11Texture2D> boxTex;
    ComPtr<ID3D11RenderTargetView> boxRtv;
    device->CreateTexture2D(&td, nullptr, &boxTex);
    device->CreateRenderTargetView(boxTex.Get(), nullptr, &boxRtv);
    // A target of the tracing pass's own (UE's reflections): 16-bit float, the eye pair's size.
    ComPtr<ID3D11Texture2D> traceTex;
    ComPtr<ID3D11RenderTargetView> traceRtv;
    ComPtr<ID3D11PixelShader> tracePs;
    {
        D3D11_TEXTURE2D_DESC fd = td;
        fd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        fd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        device->CreateTexture2D(&fd, nullptr, &traceTex);
        device->CreateRenderTargetView(traceTex.Get(), nullptr, &traceRtv);
        const ComPtr<ID3DBlob> c = compile(kShaders, "ps_trace", "ps_5_0");
        if (!c)
            return 1;
        device->CreatePixelShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &tracePs);
    }
    // The tracing pass's filter (UE's reflection filter over time): a compute pass reading the tracing pass's target,
    // writing a float target of its own. And an ambient occlusion target: 8-bit, one channel.
    ComPtr<ID3D11Texture2D> filterTex, aoTex;
    ComPtr<ID3D11UnorderedAccessView> filterUav;
    ComPtr<ID3D11ShaderResourceView> traceSrv;
    ComPtr<ID3D11RenderTargetView> aoRtv;
    {
        D3D11_TEXTURE2D_DESC fd = td;
        fd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        fd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        device->CreateTexture2D(&fd, nullptr, &filterTex);
        device->CreateUnorderedAccessView(filterTex.Get(), nullptr, &filterUav);
        device->CreateShaderResourceView(traceTex.Get(), nullptr, &traceSrv);
        fd.Format = DXGI_FORMAT_R8_UNORM;
        fd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        device->CreateTexture2D(&fd, nullptr, &aoTex);
        device->CreateRenderTargetView(aoTex.Get(), nullptr, &aoRtv);
    }
    ComPtr<ID3D11VertexShader> boxVs;
    ComPtr<ID3D11PixelShader> boxPs;
    ComPtr<ID3D11Buffer> boxVsParams, boxPsParams;
    {
        const ComPtr<ID3DBlob> a = compile(kShaders, "vs_box", "vs_5_0"), b = compile(kShaders, "ps_box", "ps_5_0");
        if (!a || !b)
            return 1;
        device->CreateVertexShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &boxVs);
        device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &boxPs);
        const D3D11_BUFFER_DESC boxBd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        device->CreateBuffer(&boxBd, nullptr, &boxVsParams);
        device->CreateBuffer(&boxBd, nullptr, &boxPsParams);
    }
    // Each eye's fog volume: one froxel per 8x8 pixels, 4 slices.
    ComPtr<ID3D11ComputeShader> fogCs;
    ComPtr<ID3D11UnorderedAccessView> fogUav[2];
    ComPtr<ID3D11ShaderResourceView> fogSrv[2];
    ComPtr<ID3D11Buffer> fogParams;
    {
        const ComPtr<ID3DBlob> fogCode = compile(kShaders, "cs_fog", "cs_5_0");
        if (!fogCode)
            return 1;
        device->CreateComputeShader(fogCode->GetBufferPointer(), fogCode->GetBufferSize(), nullptr, &fogCs);
        const D3D11_TEXTURE3D_DESC vd = {static_cast<UINT>(w) / 8, static_cast<UINT>(h) / 8, 4, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                         D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        for (int e = 0; e < 2; ++e) {
            ComPtr<ID3D11Texture3D> volume;
            device->CreateTexture3D(&vd, nullptr, &volume);
            device->CreateUnorderedAccessView(volume.Get(), nullptr, &fogUav[e]);
            device->CreateShaderResourceView(volume.Get(), nullptr, &fogSrv[e]);
        }
        const D3D11_BUFFER_DESC fbd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        device->CreateBuffer(&fbd, nullptr, &fogParams);
    }
    // A texture that is not the eye pair's (no twin): 16x16, 2x2-texel checks, read through a screen-to-UV rule.
    ComPtr<ID3D11ShaderResourceView> foreignSrv;
    {
        uint8_t checks[16 * 16];
        for (int i = 0; i < 256; ++i)
            checks[i] = ((i % 16) / 2 + (i / 16) / 2) % 2 ? 255 : 0;
        const D3D11_TEXTURE2D_DESC fd = {16, 16, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                                         D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {checks, 16, 0};
        ComPtr<ID3D11Texture2D> foreignTex;
        device->CreateTexture2D(&fd, &init, &foreignTex);
        device->CreateShaderResourceView(foreignTex.Get(), nullptr, &foreignSrv);
    }
    // The per-eye passes' parameters (UE's single-frame uniform buffers, written before each use).
    D3D11_BUFFER_DESC pd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> rectParams, csParams;
    device->CreateBuffer(&pd, nullptr, &rectParams);
    device->CreateBuffer(&pd, nullptr, &csParams);
    D3D11_BLEND_DESC bld{};
    bld.RenderTarget[0].BlendEnable = TRUE;
    bld.RenderTarget[0].SrcBlend = bld.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].SrcBlendAlpha = bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> addBlend;
    device->CreateBlendState(&bld, &addBlend);
    // Each eye's HZB: 100x100 (not 80: W / 160 would equal the projection's 0.8), 2 mips (UE's 2048x2048, 11), R32F; the eye depth read through an SRV.
    ComPtr<ID3D11Texture2D> hzbTex[2];
    ComPtr<ID3D11UnorderedAccessView> hzbUav[2];
    ComPtr<ID3D11ShaderResourceView> hzbSrv[2];
    {
        D3D11_TEXTURE2D_DESC hzd = {100, 100, 2, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        for (int e = 0; e < 2; ++e) {
            device->CreateTexture2D(&hzd, nullptr, &hzbTex[e]);
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_FLOAT;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(hzbTex[e].Get(), &ud, &hzbUav[e]);
            device->CreateShaderResourceView(hzbTex[e].Get(), nullptr, &hzbSrv[e]);
        }
    }
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd2{};
        sd2.Format = DXGI_FORMAT_R32_FLOAT;
        sd2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd2.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(depth.Get(), &sd2, &depthSrv);
    }
    ComPtr<ID3D11Buffer> hzbParams, hzbUseParams;
    device->CreateBuffer(&pd, nullptr, &hzbParams);
    device->CreateBuffer(&pd, nullptr, &hzbUseParams);
    // A target at output resolution (taller than the eye pair's): the first pass into it ends the per-eye passes.
    D3D11_TEXTURE2D_DESC od = td;
    od.Width = 64;
    od.Height = 128;
    od.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> outputTex;
    device->CreateTexture2D(&od, nullptr, &outputTex);
    ComPtr<ID3D11RenderTargetView> outputRtv;
    device->CreateRenderTargetView(outputTex.Get(), nullptr, &outputRtv);
    // ACC's velocity target (RGBA16 UNORM), cleared to 0 (nothing moving) each frame.
    D3D11_TEXTURE2D_DESC vd = td;
    vd.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
    vd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;  // as ACC: its upscaler reads it
    ComPtr<ID3D11Texture2D> velocityTex;
    device->CreateTexture2D(&vd, nullptr, &velocityTex);
    ComPtr<ID3D11RenderTargetView> velocityRtv;
    device->CreateRenderTargetView(velocityTex.Get(), nullptr, &velocityRtv);
    // A screen-space input (UE's decal buffers): cleared each frame, read by the base pass.
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> screenTex;
    device->CreateTexture2D(&td, nullptr, &screenTex);
    ComPtr<ID3D11RenderTargetView> screenRtv;
    ComPtr<ID3D11ShaderResourceView> screenSrv;
    device->CreateRenderTargetView(screenTex.Get(), nullptr, &screenRtv);
    device->CreateShaderResourceView(screenTex.Get(), nullptr, &screenSrv);
    D3D11_DEPTH_STENCIL_DESC equal{};
    equal.DepthEnable = TRUE;
    equal.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    equal.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;  // UE's base pass after its prepass: near or equal, no writes
    ComPtr<ID3D11DepthStencilState> equalState;
    device->CreateDepthStencilState(&equal, &equalState);
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_GREATER;  // reversed Z
    ComPtr<ID3D11DepthStencilState> depthState;
    device->CreateDepthStencilState(&ds, &depthState);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    device->CreateRasterizerState(&rd, &raster);

    // UE's light grid for each eye: cells of 16 px (shift 4) over the 128x96 eye, 2 depth slices; each cell's first uint
    // its own index (+ 1000 for the right eye), so the focus grid shows which eye cell each focus cell took.
    constexpr uint32_t kGridShift = 4, kGx = 8, kGy = 6, kGz = 2, kCells = kGx * kGy * kGz;
    ComPtr<ID3D11Buffer> fwdCb, gridBuf[2];
    ComPtr<ID3D11ShaderResourceView> gridSrv[2];
    const uint32_t fwd[16] = {7, 2, 0, kCells, kGx, kGy, kGz, 32, kGridShift, 0, 0, 0, 0, 0, 0, 0};
    {
        const D3D11_BUFFER_DESC cd = {sizeof(fwd), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        device->CreateBuffer(&cd, nullptr, &fwdCb);  // written each frame below, as UE writes its uniform buffers
        for (int e = 0; e < 2; ++e) {
            std::vector<uint32_t> cells(kCells * 2);
            for (uint32_t i = 0; i < kCells; ++i) {
                cells[i * 2] = i + 1000u * static_cast<uint32_t>(e);
                cells[i * 2 + 1] = 7;
            }
            const D3D11_BUFFER_DESC gd = {kCells * 2 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
            const D3D11_SUBRESOURCE_DATA gi = {cells.data(), 0, 0};
            device->CreateBuffer(&gd, &gi, &gridBuf[e]);
            D3D11_SHADER_RESOURCE_VIEW_DESC gsd{};
            gsd.Format = DXGI_FORMAT_R32_UINT;
            gsd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            gsd.Buffer.NumElements = kCells * 2;
            device->CreateShaderResourceView(gridBuf[e].Get(), &gsd, &gridSrv[e]);
        }
    }
    bool gameStateKept = true;
    // Round 0: the focus views pasted into the eyes (baseline runs). Round 1: the API path composed by the layer: the focus
    // views at the adapter's size, no paste, the atlas handed over at each frame's end.
    acc::ApiFocusTotals t0{};
    int atlases = 0;
    float lastUv[4][4] = {};
    simqvfr::Views4Frame lastRecord{};
    bool recorded = false;
    // Round 2: ACC without DLSS: no upscale, its tone mapping at the eye's size into an 8-bit eye-size target, a 3D
    // colour table among its inputs; drawn again for the focus views by the per-eye passes, and that twin composed.
    ComPtr<ID3D11Texture2D> eyeToneTex[2], lutTex;  // one target per eye, as ACC tone-maps them
    ComPtr<ID3D11RenderTargetView> eyeToneRtv[2];
    ComPtr<ID3D11ShaderResourceView> lutSrv;
    {
        const D3D11_TEXTURE2D_DESC toneDesc = {static_cast<UINT>(bw), static_cast<UINT>(bh), 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM,
                                               {1, 0}, D3D11_USAGE_DEFAULT,
                                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        for (int e = 0; e < 2; ++e) {
            device->CreateTexture2D(&toneDesc, nullptr, &eyeToneTex[e]);
            device->CreateRenderTargetView(eyeToneTex[e].Get(), nullptr, &eyeToneRtv[e]);
        }
        const uint32_t lut[8] = {0xff000000u, 0xff0000ffu, 0xff00ff00u, 0xff00ffffu, 0xffff0000u, 0xffff00ffu, 0xffffff00u, 0xffffffffu};
        const D3D11_TEXTURE3D_DESC ld = {2, 2, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA li = {lut, 8, 16};
        ComPtr<ID3D11Texture3D> lut3;
        device->CreateTexture3D(&ld, &li, &lut3);
        device->CreateShaderResourceView(lut3.Get(), nullptr, &lutSrv);
    }
    int atlases2 = 0;
    float lastUv2[4][4] = {};
    ID3D11Texture2D* lastAtlas2 = nullptr;
    // Round 3: composed again (ACC's DLSS on), and at its 5th frame a live change to smaller focus views and a smaller
    // box: within the twins' capacity, so nothing is made again (2026-11-28: every live step remade ~2 GB of twins, a
    // hitch); every gate after it must agree as before.
    acc::ApiFocusTotals t1{}, tSoft{}, tSoftEnd{}, tHard{}, tHardEnd{};
    int atlases3 = 0;
    float lastUv3[4][4] = {};
    // (round 3 runs before round 2, and ends back at round 1's size: round 2's checks are as before)
    const int roundOrder[4] = {0, 1, 3, 2};
    for (const int round : roundOrder) {
    if (round == 1) {
        t0 = acc::api_focus_totals();
        acc::api_focus_test_set_composed(true);
        acc::api_focus_set_layout(78, 60, 0.4, 0.45);
    }
    // Round 3's frames: 0-4 at round 1's size; 5 the live change (within the twins), gates on 6-8; 10 everything made
    // again at the same size (as before this change), gates on 11-13 under the same still gaze: every gate value must be
    // the same both ways (what the live change keeps is exactly what remaking gives); 15 back to round 1's size.
    for (int frame = 0; frame < (round == 3 ? 19 : 5); ++frame) {
        // a run of live steps as a player makes them (the box narrowed, then the density down), each a frame apart
        if (round == 3 && frame == 5)
            tSoft = acc::api_focus_totals();
        if (round == 3 && frame == 5)
            acc::api_focus_set_layout(70, 60, 0.36, 0.45);
        if (round == 3 && frame == 6)
            acc::api_focus_set_layout(70, 52, 0.36, 0.36);
        if (round == 3 && frame == 7) {
            acc::api_focus_set_layout(62, 46, 0.32, 0.32);  // (the density as round 1: about 1 focus pixel per eye pixel)
            acc::api_focus_test_more_gates(3);
        }
        if (round == 3 && frame == 11)
            tSoftEnd = acc::api_focus_totals();
        if (round == 3 && frame == 12) {
            tHard = acc::api_focus_totals();
            acc::api_focus_test_remake();
            acc::api_focus_test_more_gates(3);
        }
        if (round == 3 && frame == 16)
            tHardEnd = acc::api_focus_totals();
        if (round == 3 && frame == 17)
            acc::api_focus_set_layout(78, 60, 0.4, 0.45);  // back to round 1's (within the twins: resized, not made again)
        if (round == 2 && frame == 0) {  // the reflections' switch twice: traced again, then the hybrid;
            acc::api_focus_test_switch(2);
            acc::api_focus_test_switch(2);
            acc::api_focus_test_switch(3);  // and its filter: the game's own -> our blur
        }
        if (round == 1 && frame == 2)  // a development switch: the filter's image from the unfiltered tracing image
            acc::api_focus_test_switch(3);
        if (round == 1 && frame == 4)
            acc::api_focus_test_switch(3);
        if (round == 0 && frame == 3)  // a dump frame (the development key): every per-eye pass compared, focus against eye
            acc::api_focus_test_dump();
        {  // the gaze moves every frame: the focus boxes follow it (step 7)
            const int gf = round == 3 ? (frame < 5 ? frame : 2) : frame;  // (round 3: still after the live change)
            const float g[2][2] = {{0.04f * gf, -0.03f * gf}, {0.04f * gf, -0.03f * gf}};
            const bool gv[2] = {true, true};
            acc::api_focus_set_gaze(g, gv, true);
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(view.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 2048, 0.1, 0, w, h, bw, bh, share);  // left eye
            context->Unmap(view.Get(), 0);
        }
        if (SUCCEEDED(context->Map(instanced.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 1024, -0.1, w + 2, w, h, bw, bh, share);  // right eye
            context->Unmap(instanced.Get(), 0);
        }
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
        context->OMSetDepthStencilState(depthState.Get(), 0);
        context->RSSetState(raster.Get());
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(nullptr, nullptr, 0);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Buffer* cbs[3] = {pad.Get(), view.Get(), instanced.Get()};
        // A half-size pair before the eyes (before any full-size View in frame 0): not the eyes' focus boxes.
        if (SUCCEEDED(context->Map(halfView.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 2048, 0.1, 0, 64, 48, 132, 51, 128.0f / 130);
            context->Unmap(halfView.Get(), 0);
        }
        if (SUCCEEDED(context->Map(halfInstanced.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 1024, -0.1, 66, 64, 48, 132, 51, 128.0f / 130);
            context->Unmap(halfInstanced.Get(), 0);
        }
        {
            ID3D11Buffer* halfCbs[3] = {pad.Get(), halfView.Get(), halfInstanced.Get()};
            context->VSSetConstantBuffers(0, 3, halfCbs);
            context->OMSetRenderTargets(0, nullptr, halfDsv.Get());
            const D3D11_VIEWPORT hvp = {0, 0, 130, 48, 0, 1};
            context->RSSetViewports(1, &hvp);
            context->DrawInstanced(9, 2, 0, 0);
            context->VSSetConstantBuffers(0, 3, cbs);
        }
        // A planar reflection before the eyes, as ACC draws one: its own View (rect 0,0, 64x16, another projection)
        // with the eye pair's BufferSize, drawn two-eye-looking into the eye depth's corner (2026-11-15 09:32: taken
        // for the left eye). Not an eye: not drawn again, and not the left eye's focus box.
        if (SUCCEEDED(context->Map(reflectionView.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 2048, 0.4, 0, 64, 16, bw, bh, 1.0f);
            context->Unmap(reflectionView.Get(), 0);
        }
        {
            ID3D11Buffer* reflectionCbs[3] = {pad.Get(), reflectionView.Get(), reflectionView.Get()};
            context->VSSetConstantBuffers(0, 3, reflectionCbs);
            context->OMSetRenderTargets(0, nullptr, dsv.Get());
            const D3D11_VIEWPORT rvp = {0, 0, 64, 16, 0, 1};
            context->RSSetViewports(1, &rvp);
            context->DrawInstanced(9, 2, 0, 0);
            context->VSSetConstantBuffers(0, 3, cbs);
            context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);  // UE's clear before its prepass
        }
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        const D3D11_VIEWPORT vp = {0, 0, 2 * w + 2, h, 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(2 * w + 2), static_cast<LONG>(h)};
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context->VSSetConstantBuffers(0, 3, cbs);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(nullptr, nullptr, 0);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (int i = 0; i < 12; ++i)  // UE's prepass: many draws (the gate waits for a real share of them)
            context->DrawInstanced(9, 2, 0, 0);
        // Each eye's HZB from the depth, by compute with no View bound (the depth unbound as a target around it).
        context->OMSetRenderTargets(0, nullptr, nullptr);
        for (int e = 0; e < 2; ++e) {
            const float x = e == 0 ? 0.0f : w + 2;
            if (SUCCEEDED(context->Map(hzbParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                const float hp[8] = {w, h, x, 0, x / bw, (x + w) / bw, 0, 0};
                std::memcpy(m.pData, hp, sizeof(hp));
                context->Unmap(hzbParams.Get(), 0);
            }
            ID3D11Buffer* hzbCbs[1] = {hzbParams.Get()};
            context->CSSetConstantBuffers(0, 1, hzbCbs);
            ID3D11ShaderResourceView* din = depthSrv.Get();
            context->CSSetShaderResources(0, 1, &din);
            ID3D11UnorderedAccessView* hzbOut = hzbUav[e].Get();
            context->CSSetUnorderedAccessViews(0, 1, &hzbOut, nullptr);
            context->CSSetShader(hzbCs.Get(), nullptr, 0);
            context->Dispatch(static_cast<UINT>(w / 2 + 7) / 8, static_cast<UINT>(h / 2 + 7) / 8, 1);
            ID3D11UnorderedAccessView* noU = nullptr;
            ID3D11ShaderResourceView* noS = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &noU, nullptr);
            context->CSSetShaderResources(0, 1, &noS);
        }
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        // The shadow map's draw.
        context->OMSetRenderTargets(0, nullptr, shadowDsv.Get());
        context->DrawInstanced(9, 2, 0, 0);
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        // What the game sees after the draw: its own targets, viewport and View buffers.
        {
            ID3D11DepthStencilView* boundDsv = nullptr;
            ID3D11RenderTargetView* boundRtv = nullptr;
            context->OMGetRenderTargets(1, &boundRtv, &boundDsv);
            UINT n = 1;
            D3D11_VIEWPORT got{};
            context->RSGetViewports(&n, &got);
            ID3D11Buffer* got3[3] = {};
            context->VSGetConstantBuffers(0, 3, got3);
            gameStateKept = gameStateKept && boundDsv == dsv.Get() && !boundRtv && n == 1 && got.Width == vp.Width &&
                            got3[1] == view.Get() && got3[2] == instanced.Get();
            for (ID3D11Buffer* b : got3)
                if (b)
                    b->Release();
            if (boundDsv)
                boundDsv->Release();
            if (boundRtv)
                boundRtv->Release();
        }
        // The base pass after the prepass (the depth gate at its start): the GBuffer on the eye depth.
        const float screenClear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        context->ClearRenderTargetView(screenRtv.Get(), screenClear);
        ID3D11RenderTargetView* r[3] = {rtv[0].Get(), rtv[1].Get(), rtv[2].Get()};
        const float black[4] = {};
        for (auto& v : rtv)
            context->ClearRenderTargetView(v.Get(), black);
        context->OMSetRenderTargets(3, r, dsv.Get());
        context->OMSetDepthStencilState(equalState.Get(), 0);
        context->PSSetShader(psBase.Get(), nullptr, 0);
        ID3D11ShaderResourceView* in = screenSrv.Get();
        context->PSSetShaderResources(0, 1, &in);
        for (int i = 0; i < 12; ++i)
            context->DrawInstanced(9, 2, 0, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(0, 1, &none);
        // A pass after it (the GBuffer gate's moment).
        context->OMSetDepthStencilState(depthState.Get(), 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->Draw(3, 0);
        // The velocity pass: the moving object's two-eye draws into the velocity target on the eye depth (near or
        // equal, no writes).
        const float zero[4] = {};
        context->ClearRenderTargetView(velocityRtv.Get(), zero);
        ID3D11RenderTargetView* vel = velocityRtv.Get();
        context->OMSetRenderTargets(1, &vel, dsv.Get());
        context->OMSetDepthStencilState(equalState.Get(), 0);
        context->VSSetShader(velVs.Get(), nullptr, 0);
        context->PSSetShader(velPs.Get(), nullptr, 0);
        for (int i = 0; i < 6; ++i)
            context->DrawInstanced(9, 2, 0, 0);
        // The per-eye passes, eye by eye: compute writes scene colour from the screen input over the eye's rectangle,
        // then a full-screen rectangle adds GBuffer target 1 into it.
        context->ClearRenderTargetView(stageRtv.Get(), zero);
        context->ClearRenderTargetView(boxRtv.Get(), zero);
        context->ClearRenderTargetView(traceRtv.Get(), zero);
        context->ClearRenderTargetView(aoRtv.Get(), zero);
        for (int e = 0; e < 2; ++e) {
            const float x = e == 0 ? 0.0f : w + 2;
            if (SUCCEEDED(context->Map(csParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                const uint32_t rect4[4] = {static_cast<uint32_t>(x), static_cast<uint32_t>(w), static_cast<uint32_t>(h), 0};
                std::memcpy(m.pData, rect4, sizeof(rect4));
                context->Unmap(csParams.Get(), 0);
            }
            ID3D11RenderTargetView* noRt = nullptr;
            context->OMSetRenderTargets(1, &noRt, nullptr);
            ID3D11Buffer* csCbs[3] = {csParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get()};
            context->CSSetConstantBuffers(0, 3, csCbs);
            ID3D11ShaderResourceView* csIn = screenSrv.Get();
            context->CSSetShaderResources(0, 1, &csIn);
            ID3D11UnorderedAccessView* csOut = sceneUav.Get();
            context->CSSetUnorderedAccessViews(0, 1, &csOut, nullptr);
            context->CSSetShader(lightCs.Get(), nullptr, 0);
            context->Dispatch(static_cast<UINT>(w) / 8, static_cast<UINT>(h) / 8, 1);
            ID3D11UnorderedAccessView* noUav = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            // The eye's fog volume, by compute with its View bound.
            if (SUCCEEDED(context->Map(fogParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                const float fp[4] = {w / 8, h / 8, 4, w / 8 + h / 8};
                std::memcpy(m.pData, fp, sizeof(fp));
                context->Unmap(fogParams.Get(), 0);
            }
            ID3D11Buffer* fogCbs[3] = {fogParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get()};
            context->CSSetConstantBuffers(0, 3, fogCbs);
            ID3D11UnorderedAccessView* fogOut = fogUav[e].Get();
            context->CSSetUnorderedAccessViews(0, 1, &fogOut, nullptr);
            context->CSSetShader(fogCs.Get(), nullptr, 0);
            context->Dispatch(static_cast<UINT>(w) / 32, static_cast<UINT>(h) / 32, 1);
            context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
            if (SUCCEEDED(context->Map(rectParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                const float rect8[8] = {w, h, 0, 0, 1 / w, 1 / h, 0, 0};  // UE's: relative to the viewport, its inverse size
                std::memcpy(m.pData, rect8, sizeof(rect8));
                context->Unmap(rectParams.Get(), 0);
            }
            ID3D11RenderTargetView* scene = rtv[0].Get();
            context->OMSetRenderTargets(1, &scene, nullptr);
            context->OMSetBlendState(addBlend.Get(), nullptr, 0xffffffff);
            const D3D11_VIEWPORT evp = {x, 0, w, h, 0, 1};
            const D3D11_RECT esc = {static_cast<LONG>(x), 0, static_cast<LONG>(x + w), static_cast<LONG>(h)};
            context->RSSetViewports(1, &evp);
            context->RSSetScissorRects(1, &esc);
            context->UpdateSubresource(fwdCb.Get(), 0, nullptr, fwd, 0, 0);
            ID3D11Buffer* rectCbs[4] = {rectParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get(), fwdCb.Get()};
            context->VSSetConstantBuffers(0, 4, rectCbs);
            context->PSSetConstantBuffers(0, 4, rectCbs);
            ID3D11ShaderResourceView* lightIn[5] = {nullptr, gbufferSrv[1].Get(), nullptr, gridSrv[e].Get(), fogSrv[e].Get()};
            context->PSSetShaderResources(0, 5, lightIn);
            context->VSSetShader(rectVs.Get(), nullptr, 0);
            context->PSSetShader(lightPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* noSrv[5] = {};
            context->PSSetShaderResources(0, 5, noSrv);
            // A pass reading the eye's HZB through its UV factor (UE's AO, SSR).
            if (SUCCEEDED(context->Map(hzbUseParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                const float up[24] = {w, h, 0, 0, 1 / w, 1 / h, 0, 0, w / 200, h / 200, x, w,
                                      w / 400, -h / 400, 0.8f, 0, bw / 64, bh / 64, 0, 0, 0.4f, -0.3f, 0.4f, 0.3f};
                std::memcpy(m.pData, up, sizeof(up));
                context->Unmap(hzbUseParams.Get(), 0);
            }
            ID3D11RenderTargetView* sceneAndStage[2] = {rtv[0].Get(), stageRtv.Get()};
            context->OMSetRenderTargets(2, sceneAndStage, nullptr);
            ID3D11Buffer* useCbs[3] = {hzbUseParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get()};
            context->VSSetConstantBuffers(0, 3, useCbs);
            context->PSSetConstantBuffers(0, 3, useCbs);
            ID3D11ShaderResourceView* hzbIn[4] = {nullptr, nullptr, hzbSrv[e].Get(), foreignSrv.Get()};
            context->PSSetShaderResources(0, 4, hzbIn);
            context->PSSetShader(hzbPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* noSrv4[4] = {};
            context->PSSetShaderResources(0, 4, noSrv4);
            context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            // A tracing pass (reflections): its own float target, the eye's HZB and a taller texture among its inputs.
            {
                if (SUCCEEDED(context->Map(rectParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                    const float rect8[8] = {w, h, 0, 0, 1 / w, 1 / h, 0, 0};
                    std::memcpy(m.pData, rect8, sizeof(rect8));
                    context->Unmap(rectParams.Get(), 0);
                }
                ID3D11RenderTargetView* traceOut = traceRtv.Get();
                context->OMSetRenderTargets(1, &traceOut, nullptr);
                ID3D11Buffer* traceCbs[3] = {rectParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get()};
                context->VSSetConstantBuffers(0, 3, traceCbs);
                context->PSSetConstantBuffers(0, 3, traceCbs);
                ID3D11ShaderResourceView* traceIn[4] = {nullptr, upSrv.Get(), hzbSrv[e].Get(), nullptr};
                context->PSSetShaderResources(0, 4, traceIn);
                context->VSSetShader(rectVs.Get(), nullptr, 0);
                context->PSSetShader(tracePs.Get(), nullptr, 0);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* noTrace[4] = {};
                context->PSSetShaderResources(0, 4, noTrace);
                // The ambient occlusion pass: full screen into the 8-bit one-channel target, the eye's HZB read.
                ID3D11RenderTargetView* aoOut = aoRtv.Get();
                context->OMSetRenderTargets(1, &aoOut, nullptr);
                ID3D11ShaderResourceView* aoIn[4] = {nullptr, nullptr, hzbSrv[e].Get(), nullptr};
                context->PSSetShaderResources(0, 4, aoIn);
                context->Draw(3, 0);
                context->PSSetShaderResources(0, 4, noTrace);
                // The tracing pass's filter, by compute: reads the tracing pass's target.
                ID3D11RenderTargetView* noTarget = nullptr;
                context->OMSetRenderTargets(1, &noTarget, nullptr);
                if (SUCCEEDED(context->Map(csParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                    const uint32_t rect4[4] = {static_cast<uint32_t>(x), static_cast<uint32_t>(w), static_cast<uint32_t>(h), 0};
                    std::memcpy(m.pData, rect4, sizeof(rect4));
                    context->Unmap(csParams.Get(), 0);
                }
                ID3D11Buffer* filterCbs[3] = {csParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get()};
                context->CSSetConstantBuffers(0, 3, filterCbs);
                ID3D11ShaderResourceView* filterIn = traceSrv.Get();
                context->CSSetShaderResources(0, 1, &filterIn);
                ID3D11UnorderedAccessView* filterOut = filterUav.Get();
                context->CSSetUnorderedAccessViews(0, 1, &filterOut, nullptr);
                context->CSSetShader(lightCs.Get(), nullptr, 0);
                context->Dispatch(static_cast<UINT>(w) / 8, static_cast<UINT>(h) / 8, 1);
                ID3D11UnorderedAccessView* noFilter = nullptr;
                context->CSSetUnorderedAccessViews(0, 1, &noFilter, nullptr);
                ID3D11ShaderResourceView* noFilterIn = nullptr;
                context->CSSetShaderResources(0, 1, &noFilterIn);
            }
            // A box draw (a decal, an AO volume): a 6 m square 5 m ahead as the box's own x, y in -1..1 and beyond.
            // Its box -> clip = box -> view x the eye's projection; its pixel -> box = the inverse of box -> clip ->
            // the eye's pixels (x, y, device depth, 1). Neither is in the View; both are the eye's.
            {
                fv::detail::M4 boxToView, proj, toSv;
                boxToView.m[0][0] = boxToView.m[1][1] = 3;
                boxToView.m[2][2] = boxToView.m[3][3] = 1;
                boxToView.m[3][2] = 5;
                proj.m[0][0] = 0.8;
                proj.m[1][1] = 1.0;
                proj.m[2][0] = e == 0 ? 0.1 : -0.1;
                proj.m[2][3] = 1;
                proj.m[3][2] = 1.0;
                const fv::detail::M4 boxToClip = fv::detail::mul(boxToView, proj);
                toSv.m[0][0] = w / 2;  // clip -> (pixel x, pixel y, depth, 1) x w
                toSv.m[1][1] = -h / 2;
                toSv.m[2][2] = 1;
                toSv.m[3][0] = x + w / 2;
                toSv.m[3][1] = h / 2;
                toSv.m[3][3] = 1;
                fv::detail::M4 svToBox;
                fv::detail::invert(fv::detail::mul(boxToClip, toSv), svToBox);
                float vsp[64] = {0, 0, 0, 1, 1.5f, 2.5f, 0, 1, 0, 0, 1, 1, 0, 0.155f, 0, 0.18f}, psp[64] = {};
                fv::detail::store(vsp, 4, boxToClip);
                fv::detail::store(psp, 0, svToBox);
                psp[16] = 1;
                psp[17] = 0.026f;
                psp[19] = 4;
                if (SUCCEEDED(context->Map(boxVsParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                    std::memcpy(m.pData, vsp, sizeof(vsp));
                    context->Unmap(boxVsParams.Get(), 0);
                }
                if (SUCCEEDED(context->Map(boxPsParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                    std::memcpy(m.pData, psp, sizeof(psp));
                    context->Unmap(boxPsParams.Get(), 0);
                }
                ID3D11RenderTargetView* boxOut = boxRtv.Get();
                context->OMSetRenderTargets(1, &boxOut, nullptr);
                ID3D11Buffer* bv = boxVsParams.Get();
                ID3D11Buffer* bp = boxPsParams.Get();
                context->VSSetConstantBuffers(0, 1, &bv);
                context->PSSetConstantBuffers(0, 1, &bp);
                context->VSSetShader(boxVs.Get(), nullptr, 0);
                context->PSSetShader(boxPs.Get(), nullptr, 0);
                context->Draw(3, 0);
            }
        }
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context->VSSetConstantBuffers(0, 3, cbs);
        context->PSSetConstantBuffers(0, 3, cbs);
        // Translucency: two-eye draws on the eye depth into a target of their own (GBuffer target 2 here, like UE's
        // separate translucency): the light gate reads scene colour (target 0) as the per-eye passes left it.
        ID3D11RenderTargetView* sceneColour = rtv[2].Get();
        context->OMSetRenderTargets(1, &sceneColour, dsv.Get());
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        for (int i = 0; i < 4; ++i)
            context->DrawInstanced(9, 2, 0, 0);
        // The first pass at output resolution (UE's DLSS / upscale): the light gate's moment.
        ID3D11RenderTargetView* out = outputRtv.Get();
        context->OMSetRenderTargets(1, &out, nullptr);
        const D3D11_VIEWPORT ovp = {0, 0, 64, 128, 0, 1};
        context->RSSetViewports(1, &ovp);
        context->Draw(3, 0);
        // The post chain, eye by eye (the same textures for both, as ACC): upscale, bloom, tone mapping.
        const auto rect = [&](float pw, float ph, float uw, float uh, float ux, float tw, float th) {
            if (SUCCEEDED(context->Map(postRect.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                const float r[12] = {pw, ph, 0, 0, uw, uh, ux, 0, 1 / pw, 1 / ph, 1 / tw, 1 / th};
                std::memcpy(m.pData, r, sizeof(r));
                context->Unmap(postRect.Get(), 0);
            }
        };
        const auto pass = [&](ID3D11RenderTargetView* target, float x, float pw, float ph, ID3D11PixelShader* shader,
                              ID3D11ShaderResourceView* in0, ID3D11ShaderResourceView* in1) {
            ID3D11ShaderResourceView* none2[2] = {};
            context->PSSetShaderResources(0, 2, none2);
            context->OMSetRenderTargets(1, &target, nullptr);
            const D3D11_VIEWPORT pvp = {x, 0, pw, ph, 0, 1};
            const D3D11_RECT psc = {static_cast<LONG>(x), 0, static_cast<LONG>(x + pw), static_cast<LONG>(ph)};
            context->RSSetViewports(1, &pvp);
            context->RSSetScissorRects(1, &psc);
            ID3D11ShaderResourceView* in[2] = {in0, in1};
            context->PSSetShaderResources(0, 2, in);
            context->VSSetShader(postVs.Get(), nullptr, 0);
            context->PSSetShader(shader, nullptr, 0);
            context->Draw(3, 0);
        };
        if (SUCCEEDED(context->Map(toneParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            const float tc[4] = {(wout - 0.5f) / cw, (houtPx - 0.5f) / ch, (wout / 2 - 0.5f) / (cw / 2), (houtPx / 2 - 0.5f) / (ch / 2)};
            std::memcpy(m.pData, tc, sizeof(tc));
            context->Unmap(toneParams.Get(), 0);
        }
        for (int e = 0; e < 2 && round == 2; ++e) {  // no DLSS: tone mapping at the eye's size
            ID3D11Buffer* postCbs[2] = {toneParams.Get(), postRect.Get()};
            context->VSSetConstantBuffers(0, 2, postCbs);
            context->PSSetConstantBuffers(0, 2, postCbs);
            rect(w, h, w, h, e == 0 ? 0.0f : w + 2, bw, bh);
            ID3D11ShaderResourceView* table = lutSrv.Get();
            context->PSSetShaderResources(2, 1, &table);
            pass(eyeToneRtv[e].Get(), e == 0 ? 0.0f : w + 2, w, h, tonePs.Get(), gbufferSrv[0].Get(), gbufferSrv[0].Get());
            ID3D11ShaderResourceView* noTable = nullptr;
            context->PSSetShaderResources(2, 1, &noTable);
        }
        if (round == 2)  // ... and the game uses the left eye's target again before the frame ends (2026-11-23 16:26:
            context->ClearRenderTargetView(eyeToneRtv[0].Get(), zero);  // the left focus view black in the atlas)
        for (int e = 0; e < 2 && (round < 2 || round == 3); ++e) {
            ID3D11Buffer* postCbs[2] = {toneParams.Get(), postRect.Get()};
            context->VSSetConstantBuffers(0, 2, postCbs);
            context->PSSetConstantBuffers(0, 2, postCbs);
            rect(wout, houtPx, w, h, e == 0 ? 0.0f : w + 2, bw, bh);  // the eye's scene colour to its output size
            pass(upRtv.Get(), 0, wout, houtPx, upscalePs.Get(), gbufferSrv[0].Get(), nullptr);
            rect(wout / 2, houtPx / 2, wout, houtPx, 0, cw, ch);
            pass(bloomRtv.Get(), 0, wout / 2, houtPx / 2, bloomPs.Get(), upSrv.Get(), nullptr);
            rect(wout, houtPx, wout, houtPx, 0, cw, ch);
            pass(finalRtv.Get(), e * wout, wout, houtPx, tonePs.Get(), upSrv.Get(), bloomSrv.Get());
        }
        ID3D11ShaderResourceView* none2[2] = {};
        context->PSSetShaderResources(0, 2, none2);
        if (round == 1 || round == 3) {  // xrEndFrame: the layer takes the four views
            ID3D11Texture2D* const eyeImages[2] = {finalTex.Get(), finalTex.Get()};
            const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(wout), static_cast<int32_t>(houtPx)}},
                                        {{static_cast<int32_t>(wout), 0}, {static_cast<int32_t>(wout), static_cast<int32_t>(houtPx)}}};
            float uv[4][4] = {};
            if (acc::api_focus_atlas(eyeImages, rects, uv)) {
                if (round == 1) {
                    ++atlases;
                    std::memcpy(lastUv, uv, sizeof(uv));
                } else if (frame > 7 && frame <= 11) {
                    ++atlases3;
                    std::memcpy(lastUv3, uv, sizeof(uv));
                }
            }
            if (round == 1)
                recorded = acc::api_focus_record(lastRecord);
            else {
                simqvfr::Views4Frame r3{};
                acc::api_focus_record(r3);
            }
        }
        if (round == 2) {  // xrEndFrame without DLSS: the eyes' final images are eye-size
            ID3D11Texture2D* const eyeImages[2] = {eyeToneTex[0].Get(), eyeToneTex[1].Get()};
            const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(w), static_cast<int32_t>(h)}},
                                        {{static_cast<int32_t>(w) + 2, 0}, {static_cast<int32_t>(w), static_cast<int32_t>(h)}}};
            float uv[4][4] = {};
            if (ID3D11Texture2D* a = acc::api_focus_atlas(eyeImages, rects, uv)) {
                ++atlases2;
                std::memcpy(lastUv2, uv, sizeof(uv));
                lastAtlas2 = a;
            }
            recorded = acc::api_focus_record(lastRecord);
        }
        acc::api_focus_frame_end();
    }
    if (round == 1)
        t1 = acc::api_focus_totals();  // (round 1's checks below; round 3 has its own)
    }
    const acc::ApiFocusTotals& t = t0;
    char what[400];
    std::snprintf(what, sizeof(what), "every prepass, base pass, velocity and translucency draw drawn again (%llu of 170, +1 of the half-size pair in frame 0 before the eyes' "
                  "were known; none into the shadow map), the focus views %dx%d (the eyes', not the half-size pair's)", t.reissued,
                  t.focusSize[0], t.focusSize[1]);
    check((t.reissued == 170 || t.reissued == 171) && t.baseReissued == 60 && t.focusSize[0] == 98 && t.focusSize[1] == 72, what);  // the box in output pixels (192x144 an eye) once the post chain was seen
    check(t.viewWrites >= 10 && t.twinsMade >= 2 && t.twinsMade <= 8 && t.syntheses >= 10 && t.skippedNoView == 0 && t.skippedNoTwin == 0,
          "both View buffers copied as mapped, two focus twins (two more of the half-size pair in frame 0, dropped), made again each frame");
    check(gameStateKept, "the game's depth target, viewport and View buffers bound again after each re-issue");
    std::snprintf(what, sizeof(what), "the two-eye re-issues batched: %llu recorded on our deferred context, executed in %llu "
                  "lists (the gates below compare what those drew)", t.batchedDraws, t.batches);
    check(t.batchedDraws >= 150 && t.batches >= 10 && t.batches < t.batchedDraws, what);
    std::snprintf(what, sizeof(what), "parameter buffer rewrites replayed from the cache (%llu, %llu worked out) and bound "
                  "from the pool (%llu), every gate after them as before", t.rewriteHits, t.rewriteMisses, t.poolHits);
    check(t.rewriteHits > 0 && t.rewriteMisses > 0 && t.poolHits > 0, what);
    std::snprintf(what, sizeof(what), "the depth gate ran (%llu) and both eyes agree at 0,0: %.2f%% and %.2f%% (best offsets "
                  "%d,%d and %d,%d)", t.gates, t.lastAgree[0] * 100, t.lastAgree[1] * 100, t.lastBest[0][0],
                  t.lastBest[0][1], t.lastBest[1][0], t.lastBest[1][1]);
    check(t.gates == 2 && t.lastAgree[0] > 0.97 && t.lastAgree[1] > 0.97 && t.lastBest[0][0] == 0 && t.lastBest[0][1] == 0 &&
              t.lastBest[1][0] == 0 && t.lastBest[1][1] == 0,
          what);
    {
        double worst = 1;
        for (int i = 0; i < t.gbufferTargets; ++i)
            for (int e = 0; e < 2; ++e)
                worst = std::min(worst, t.lastTargetAgree[i][e]);
        std::snprintf(what, sizeof(what), "the GBuffer gate ran (%llu) over %d targets, the twins agree with the eyes' (worst "
                      "%.2f%%); the screen input read from its twin (%llu times), cleared with the game's", t.gbufferGates,
                      t.gbufferTargets, worst * 100, t.srvsSwapped);
        check(t.gbufferGates == 2 && t.gbufferTargets == 3 && worst > 0.97 && t.srvsSwapped == 60, what);
    }
    std::snprintf(what, sizeof(what), "velocity (%llu of 30) and translucency (%llu of 20) drawn again; the velocity gate ran "
                  "(%llu): %.2f%% / %.2f%% agree, motion in %.0f%% of the eye's points, focus/eye motion x %.3f / %.3f, y "
                  "%.3f / %.3f (the remap's 2.0), its .zw depth %.2f%% / %.2f%%",
                  t.velocityReissued, t.translucentReissued, t.velocityGates, t.lastVelocityAgree[0] * 100,
                  t.lastVelocityAgree[1] * 100, t.lastVelocityWritten[0] * 100, t.lastVelocityRatio[0][0],
                  t.lastVelocityRatio[1][0], t.lastVelocityRatio[0][1], t.lastVelocityRatio[1][1],
                  t.lastVelocityDepthAgree[0] * 100, t.lastVelocityDepthAgree[1] * 100);
    check(t.velocityReissued == 30 && t.translucentReissued == 20 && t.velocityGates == 2 && t.lastVelocityAgree[0] > 0.97 &&
              t.lastVelocityAgree[1] > 0.97 && t.lastVelocityWritten[0] > 0.2 && t.lastVelocityDepthAgree[0] > 0.97 &&
              t.lastVelocityDepthAgree[1] > 0.97,  // (the motion ratio is no longer the remap's alone: the box moves with the gaze)
          what);
    std::snprintf(what, sizeof(what), "the per-eye census written at the gate frame after the 1st counted gate: %llu single-eye draws/dispatches "
                  "from the prepass on (each eye's HZB build, compute, light, HZB-reading and box draws, the pass after the base "
                  "pass, the output pass), %llu with the eye's geometry in another constant buffer", t.censusRecords,
                  t.censusWithRect);
    check(t.censusRecords == 26 && t.censusWithRect >= 8, what);
    std::snprintf(what, sizeof(what), "the per-eye passes drawn again for the focus views: %llu draws and %llu dispatches "
                  "(of 50 and 30: per eye and frame a light, an HZB-reading, a tracing, an AO and a box draw, two compute passes and an HZB build), "
                  "%llu parameter buffers rewritten; the light gate ran (%llu): %.2f%% / %.2f%% of scene colour agrees, "
                  "brightness %.3f / %.3f",
                  t.eyeDrawsReissued, t.eyeDispatchesReissued, t.cbsRewritten, t.lightGates, t.lastLightAgree[0] * 100,
                  t.lastLightAgree[1] * 100, t.lastLightRatio[0], t.lastLightRatio[1]);
    check(t.eyeDrawsReissued == 50 && t.eyeDispatchesReissued == 30 && t.cbsRewritten >= 50 && t.lightGates == 2 &&
              t.lastLightAgree[0] > 0.95 && t.lastLightAgree[1] > 0.95 && std::fabs(t.lastLightRatio[0] - 1) < 0.03 &&
              std::fabs(t.lastLightRatio[1] - 1) < 0.03,
          what);
    std::snprintf(what, sizeof(what), "the stage gate compared the HZB-reading pass's and the box draw's own targets (%d): worst %.2f%% (the HZB "
                  "remapping, projection scale and noise scale mapped to the focus view's; the box's own matrices taken to it)", t.stageTargets,
                  t.lastStageWorst * 100);
    check(t.stageTargets == 5 && t.lastStageWorst > 0.95, what);
    std::snprintf(what, sizeof(what), "a tracing pass (reflections: its own float target, the eye's HZB and a taller texture "
                  "read) not traced again for the focus views: the eye's image resampled into each focus view's, %llu times "
                  "(its target is the stage gate's third)", t.traceResamples);
    check(t.traceResamples == 10 && t.traceDraws == 10, what);
    std::snprintf(what, sizeof(what), "the ambient occlusion pass (8-bit, one channel, the eye's HZB read) and the compute pass "
                  "fed by the tracing pass take the eye's images too: %llu and %llu resamples", t.aoResamples,
                  t.traceComputeResamples);
    check(t.aoResamples == 10 && t.traceComputeResamples == 10, what);
    std::snprintf(what, sizeof(what), "those resamples follow the focus view's depth (each focus pixel takes the eye's texels "
                  "on its own surface): %llu of 30 done by depth", t.depthResamples);
    check(t.depthResamples == 30, what);
    {
        // The dump frame's files are the test's own: removed (those written since the test began).
        std::error_code ec;
        const std::filesystem::path logs = simqvfr::log_directory();
        int removed = 0;
        for (const std::filesystem::path& dir : {logs / L"captures", logs})  // images and DDS; the shaders' text
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                const std::wstring name = entry.path().filename().wstring();
                if (name.rfind(L"acc-dump-", 0) == 0 && entry.is_regular_file(ec) && entry.last_write_time(ec) >= testStart) {
                    std::filesystem::remove(entry.path(), ec);
                    ++removed;
                }
            }
        std::snprintf(what, sizeof(what), "a dump frame: %llu per-eye passes compared, the focus view against the eye at the "
                      "same points (%llu marked: a target's agreement fell in that pass), %d files written and removed",
                      t.dumpPasses, t.dumpPassesMarked, removed);
        check(t.poseChecks == 1 && t.lastPoseBest[0][0] == 0 && t.lastPoseBest[0][1] == 0 && t.lastPoseBest[1][0] == 0 &&
                  t.lastPoseBest[1][1] == 0,
              "a dump frame's pose check: the focus view's depth agrees best with the eye's unmoved (the same pose)");
        check(t.dumpPasses == 16 && t.dumpPassesMarked >= 1 && t.dumpPassesMarked <= 4 && removed > 0, what);  // 8 an eye
    }
    std::snprintf(what, sizeof(what), "a draw with its own box matrices (a decal, an AO volume: box -> clip in the vertex "
                  "shader's buffer, pixel -> box in the pixel shader's) had both taken to the focus view: %llu draws (its "
                  "target is the stage gate's second)", t.boxDraws);
    check(t.boxDraws == 10, what);
    {
        // Capture acc_artefact_frame4578, event 17152 (an AO volume in the left eye, 1039x834 at 0, 0): the game's
        // two matrices take each other back through the eye's pixels, and after the rule through the focus view's.
        const float toClip[16] = {0.588633f, -9.71882f, 0, -0.234521f, 118.257f, 2.51997f, 0, 222.196f,
                                  -72.4583f, -9.0964f, 0, 43.6316f, 35.9738f, -87.6222f, 10, -7.09568f};
        const float fromSv[16] = {1.97146e-05f, 3.9425e-06f, -1.99714e-05f, 0, 0.00024501f, -1.00149e-07f, 1.82695e-06f, 0,
                                  -0.935118f, -0.00458336f, 0.0345738f, 0.1f, -0.116703f, 0.00140363f, 0.0151438f, 0};
        const float other[16] = {-7.69137e-06f, 2.9781e-05f, 0.000120392f, 0, -0.000307244f, -1.14386e-06f, -2.70294e-06f, 0,
                                 1.20943f, -0.410477f, 0.238054f, 0.1f, 0.132043f, 0.0109697f, -0.0945596f, 0};
        const float eyeMin[2] = {0, 0}, eyeSize[2] = {1039, 834}, focusMin[2] = {1560, 0}, focusSize[2] = {1558, 1250};
        simqvfr::ClipRemap r;  // that frame's: the box 20% of the eye, the eye's centre 0.16857 off, jitter in b and d
        r.a = 5;
        r.b = -0.84598;
        r.c = 5;
        r.d = 0.00058;
        float toClipF[16], fromSvF[16];
        fv::to_clip_for_focus(toClip, r, toClipF);
        fv::from_sv_depth_for_focus(fromSv, r, eyeMin, eyeSize, focusMin, focusSize, fromSvF);
        const bool shapes = fv::to_clip_shape(toClip, 10) && fv::from_sv_depth_shape(fromSv, 10) && !fv::to_clip_shape(fromSv, 10) &&
                            !fv::from_sv_depth_shape(toClip, 10) && fv::to_clip_shape(toClipF, 10) &&
                            fv::from_sv_depth_shape(fromSvF, 10);
        const bool pairs = fv::box_matrices_pair(toClip, fromSv, eyeMin, eyeSize) && !fv::box_matrices_pair(toClip, other, eyeMin, eyeSize);
        const bool focusPairs = fv::box_matrices_pair(toClipF, fromSvF, focusMin, focusSize);
        const bool asWritten = fv::box_matrices_pair(toClip, fromSv, focusMin, focusSize);  // what the focus draw had before
        std::snprintf(what, sizeof(what), "the captured AO volume's matrices: shapes %d, a pair in the eye %d (and not with "
                      "another volume's), a pair in the focus view after the rule %d, not one there as the game wrote them %d",
                      shapes, pairs, focusPairs, !asWritten);
        check(shapes && pairs && focusPairs && !asWritten, what);
    }
    std::snprintf(what, sizeof(what), "the flip check (lit in one view, dark in the other) finds none where the lighting "
                  "agrees: largest regions %d / %d blocks, %.2f%% / %.2f%% of lit blocks", t.lastFlipLargest[0],
                  t.lastFlipLargest[1], t.lastFlipShare[0] * 100, t.lastFlipShare[1] * 100);
    check(t.lastFlipLargest[0] <= 1 && t.lastFlipLargest[1] <= 1 && t.lastFlipShare[0] < 0.02 && t.lastFlipShare[1] < 0.02, what);
    std::snprintf(what, sizeof(what), "the screen-to-UV rule into a texture with no twin taken through the clip remap "
                  "(%llu times: once per eye and frame, 5 frames)", t.screenRules);
    check(t.screenRules == 10, what);
    std::snprintf(what, sizeof(what), "each eye's fog volume given a focus twin (%llu) resampled from it every frame (%llu "
                  "times), read through the focus View's own factors", t.fogTwins, t.fogResamples);
    check(t.fogTwins >= 2 && t.fogTwins <= 4 && t.fogResamples >= 8, what);  // made again once the focus size follows the output
    std::snprintf(what, sizeof(what), "the tone mapping pass drawn again for each focus view (%llu, %llu parameter buffers "
                  "mapped); the tone gate ran (%llu): points agree %.2f%% / %.2f%%, focus/eye brightness %.3f / %.3f",
                  t.toneReissued, t.toneCbsRewritten, t.toneGates, t.lastTonePointAgree[0] * 100, t.lastTonePointAgree[1] * 100,
                  t.lastToneRatio[0], t.lastToneRatio[1]);
    check(t.toneReissued >= 8 && t.toneCbsRewritten >= 8 && t.toneGates >= 3 && t.lastTonePointAgree[0] > 0.9 &&
              t.lastTonePointAgree[1] > 0.9 && std::fabs(t.lastToneRatio[0] - 1) < 0.05 && std::fabs(t.lastToneRatio[1] - 1) < 0.05,
          what);
    std::snprintf(what, sizeof(what), "each focus view's final image put into its eye's (%llu times), texel for texel: %.2f%% / "
                  "%.2f%% of the box inside the feathered edge equal", t.pastes, t.lastComposeSame[0] * 100,
                  t.lastComposeSame[1] * 100);
    check(t.pastes >= 6 && t.lastComposeSame[0] > 0.99 && t.lastComposeSame[1] > 0.99, what);
    // The focus views' DLAA inputs (made at the first pass at output resolution, every frame with a scene): view
    // 0's vectors where the moving object was drawn: it was 0.3 m left and 0.25 m down, so to where it was is left
    // (x < 0) and down the image (y > 0).
    {
        double sx = 0, sy = 0;
        unsigned long long moving = 0, texels = 0;
        if (ID3D11Texture2D* vectors = acc::focus_dlaa_vectors(0)) {
            D3D11_TEXTURE2D_DESC vecDesc{};
            vectors->GetDesc(&vecDesc);
            D3D11_TEXTURE2D_DESC stagingDesc = vecDesc;
            stagingDesc.Usage = D3D11_USAGE_STAGING;
            stagingDesc.BindFlags = 0;
            stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> staging;
            D3D11_MAPPED_SUBRESOURCE vm{};
            if (SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
                context->CopyResource(staging.Get(), vectors);
                if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &vm))) {
                    const auto half = [](uint16_t v) {
                        const int e = (v >> 10) & 31, m = v & 1023;
                        const double f = e == 0 ? std::ldexp(m, -24) : std::ldexp(m | 1024, e - 25);
                        return v & 0x8000 ? -f : f;
                    };
                    for (UINT y = 0; y < vecDesc.Height; ++y) {
                        const uint16_t* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(vm.pData) + y * vm.RowPitch);
                        for (UINT x = 0; x < vecDesc.Width; ++x) {
                            const double vx = half(row[x * 2]), vy = half(row[x * 2 + 1]);
                            ++texels;
                            if (std::fabs(vx) + std::fabs(vy) > 0.5) {
                                ++moving;
                                sx += vx;
                                sy += vy;
                            }
                        }
                    }
                    context->Unmap(staging.Get(), 0);
                }
            }
        }
        const acc::ApiFocusTotals t2 = acc::api_focus_totals();
        std::snprintf(what, sizeof(what), "the focus views' DLAA inputs made at each scene's end (%llu frames): view 0's vectors "
                      "move in %llu of %llu texels, on average %.2f, %.2f px to where the point was (left and down the image)",
                      t2.dlaaRuns, moving, texels, moving ? sx / moving : 0.0, moving ? sy / moving : 0.0);
        check(t2.dlaaRuns >= 4 && moving * 5 > texels && moving && sx / moving < -0.5 && sy / moving > 0.5, what);
    }
    {
        std::snprintf(what, sizeof(what), "composed by the layer: the focus views at the adapter's 78x60 (%dx%d), no paste "
                      "(%llu, %llu before), the atlas in %d of 5 frames: the right focus view at %.3f, %.3f, %.3f x %.3f of it",
                      t1.focusSize[0], t1.focusSize[1], t1.pastes, t.pastes, atlases, lastUv[3][0], lastUv[3][1], lastUv[3][2],
                      lastUv[3][3]);
        const float aw = 2 * std::max(192.0f, 78.0f), ah = 2 * std::max(144.0f, 60.0f);
        check(t1.focusSize[0] == 78 && t1.focusSize[1] == 60 && t1.pastes == t.pastes && atlases >= 3 &&
                  std::fabs(lastUv[3][0] - 192 / aw) < 1e-5f && std::fabs(lastUv[3][1] - 144 / ah) < 1e-5f &&
                  std::fabs(lastUv[3][2] - 78 / aw) < 1e-5f && std::fabs(lastUv[3][3] - 60 / ah) < 1e-5f &&
                  std::fabs(lastUv[1][0] - 192 / aw) < 1e-5f && std::fabs(lastUv[1][2] - 192 / aw) < 1e-5f,
              what);
        std::snprintf(what, sizeof(what), "the focus views made at their size once, not again every frame (%llu remakes over "
                      "the composed frames)", t1.focusRemakes - t.focusRemakes);
        check(t1.focusRemakes - t.focusRemakes <= 2, what);
        // The focus boxes' convergence: the scene depth read round the left box's centre and turned into metres
        std::snprintf(what, sizeof(what), "the fixation distance read from the scene depth at the left box's centre "
                      "(%.3f m: the boxes converge there)", acc::api_focus_fixation_m());
        check(acc::api_focus_fixation_m() > 0, what);
        {  // GPU progress marks through the hooked calls (the game's draws on its immediate context, our batches, the
           // tone pass), armed at the first composed frame, and passed by the GPU
            context->Flush();
            const uint64_t issued = simqvfr::gpu_marks::issued_count();
            uint64_t passed = 0;
            for (int k = 0; k < 200 && (passed = simqvfr::gpu_marks::completed_count()) < issued; ++k)
                Sleep(10);
            std::snprintf(what, sizeof(what), "GPU progress marks through the hooks: %llu issued after the first composed "
                          "frame, %llu passed", static_cast<unsigned long long>(issued), static_cast<unsigned long long>(passed));
            check(issued >= 10 && passed == issued, what);
        }
        {  // the focus view's light grid: each focus cell holds the eye cell under its centre (from the record's box)
            std::vector<uint32_t> values;
            uint32_t dims[6] = {};
            const bool made = acc::api_focus_test_grid(1, values, dims);
            int shown = 0;
            const float* o = lastRecord.outerTan[1];
            const float* fo = lastRecord.focusTan[1];
            uint32_t n = 0, same = 0;
            const double fw = t1.focusSize[0], fh = t1.focusSize[1];
            for (uint32_t z = 0; made && z < dims[2]; ++z)
                for (uint32_t fy = 0; fy < dims[1]; ++fy)
                    for (uint32_t fx = 0; fx < dims[0]; ++fx) {
                        const double cellPx = static_cast<double>(1u << dims[3]);
                        const double px = std::min((fx + 0.5) * cellPx, fw - 0.5), py = std::min((fy + 0.5) * cellPx, fh - 0.5);
                        const double tx = fo[0] + px / fw * (fo[1] - fo[0]), ty = fo[2] + py / fh * (fo[3] - fo[2]);
                        const double ex = (tx - o[0]) / (o[1] - o[0]) * w, ey = (ty - o[2]) / (o[3] - o[2]) * h;
                        // A centre on an eye cell's edge (to 0.01 px) may take either cell.
                        const auto cell_of = [&](double ax, double ay) {
                            const uint32_t cx = std::min(kGx - 1, static_cast<uint32_t>(std::max(0.0, ax)) >> kGridShift);
                            const uint32_t cy = std::min(kGy - 1, static_cast<uint32_t>(std::max(0.0, ay)) >> kGridShift);
                            return (z * kGy + cy) * kGx + cx + 1000;
                        };
                        const uint32_t want = cell_of(ex, ey);
                        const uint32_t i = ((z * dims[1] + fy) * dims[0] + fx) * 2;
                        ++n;
                        bool ok = false;
                        for (const double dx : {-0.01, 0.0, 0.01})
                            for (const double dy : {-0.01, 0.0, 0.01})
                                ok = ok || (i + 1 < values.size() && values[i] == cell_of(ex + dx, ey + dy) && values[i + 1] == 7);
                        same += ok ? 1 : 0;
                        if (!ok && shown++ < 6)
                            std::printf("     cell %u,%u,%u: has %u, the eye cell under its centre (%.2f, %.2f eye px) is %u\n", fx,
                                        fy, z, i < values.size() ? values[i] : 0, ex, ey, want);
                    }
            std::snprintf(what, sizeof(what), "the right focus view's light grid %ux%ux%u (cells of %u px) from the eye's "
                          "%ux6x2 (cells of %u px): %u of %u cells take the eye cell under their centre (%llu grids made)",
                          dims[0], dims[1], dims[2], 1u << dims[3], dims[4], 1u << dims[5], same, n, t1.gridRemaps);
            check(made && n > 0 && same * 100 >= n * 97 && dims[4] == kGx && t1.gridRemaps >= 4, what);
        }
        {
            const float aw2 = 2 * std::max(128.0f, 78.0f), ah2 = 2 * std::max(96.0f, 60.0f);
            std::snprintf(what, sizeof(what), "without DLSS (the tone pass at the eye's size, drawn again for the focus views): "
                          "the atlas in %d of 5 frames, the right focus view at %.3f, %.3f, %.3f x %.3f of it", atlases2,
                          lastUv2[3][0], lastUv2[3][1], lastUv2[3][2], lastUv2[3][3]);
            check(atlases2 >= 3 && std::fabs(lastUv2[3][0] - 128 / aw2) < 1e-5f && std::fabs(lastUv2[3][1] - 96 / ah2) < 1e-5f &&
                      std::fabs(lastUv2[3][2] - 78 / aw2) < 1e-5f,
                  what);
            // Both focus views hold an image (each eye tone-mapped into its own target: one taken for both left the
            // left focus view empty, 2026-11-23).
            double mean[2] = {0, 0}, edge[2] = {0, 0};
            if (lastAtlas2) {
                D3D11_TEXTURE2D_DESC ad{};
                lastAtlas2->GetDesc(&ad);
                ad.Usage = D3D11_USAGE_STAGING;
                ad.BindFlags = 0;
                ad.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Texture2D> st;
                D3D11_MAPPED_SUBRESOURCE am{};
                if (SUCCEEDED(device->CreateTexture2D(&ad, nullptr, &st))) {
                    context->CopyResource(st.Get(), lastAtlas2);
                    if (SUCCEEDED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &am))) {
                        for (int e = 0; e < 2; ++e) {
                            const int x0 = static_cast<int>(lastUv2[e + 2][0] * ad.Width), y0 = static_cast<int>(lastUv2[e + 2][1] * ad.Height);
                            double sum = 0;
                            int count = 0;
                            for (int y = y0; y < y0 + 60; y += 3)
                                for (int x = x0; x < x0 + 78; x += 3) {
                                    const uint8_t* p = static_cast<const uint8_t*>(am.pData) + y * am.RowPitch + x * 4;
                                    sum += p[0] + p[1] + p[2];
                                    ++count;
                                }
                            mean[e] = count ? sum / count : 0;
                            // The image's corners against its middle: the tone pass's vignette is the eye's at the
                            // focus view's place (weak there), not a whole one across the focus view.
                            double corner = 0, middle = 0;
                            for (int y = 0; y < 6; ++y)
                                for (int x = 0; x < 6; ++x)
                                    for (int c = 0; c < 3; ++c) {
                                        const uint8_t* base = static_cast<const uint8_t*>(am.pData);
                                        corner += base[(y0 + y) * am.RowPitch + (x0 + x) * 4 + c] +
                                                  base[(y0 + 59 - y) * am.RowPitch + (x0 + x) * 4 + c];
                                        middle += 2.0 * base[(y0 + 27 + y) * am.RowPitch + (x0 + x) * 4 + c];
                                    }
                            edge[e] = middle > 0 ? corner / middle : 0;
                        }
                        context->Unmap(st.Get(), 0);
                    }
                }
            }
            std::snprintf(what, sizeof(what), "without DLSS, each focus view's final image from its own eye's target: mean "
                          "r+g+b %.1f (left) and %.1f (right) in the atlas", mean[0], mean[1]);
            check(mean[0] > 20 && mean[1] > 20, what);
            const acc::ApiFocusTotals t3 = acc::api_focus_totals();
            std::snprintf(what, sizeof(what), "without DLSS, the tone pass drawn for the focus views over the eye's screen (%llu "
                          "times): the left edge's corners against its middle %.2f (left) and %.2f (right)", t3.toneEyeScreens,
                          edge[0], edge[1]);
            std::snprintf(what, sizeof(what), "the development switch: the reflection filter's image taken from the unfiltered "
                      "tracing image while it was on (%llu times: two frames, both eyes)", t3.filterFromTrace);
        check(t3.filterFromTrace == 4, what);
        std::snprintf(what, sizeof(what), "the hybrid reflections: the tracing pass drawn again over the eye's resampled image "
                      "%llu times, the filter's image made from it by the blur %llu times, copied %llu (5 frames, both eyes)",
                      t3.traceHybrids, t3.reflectionBlurs, t3.filterCopies);
        check(t3.traceHybrids == 10 && t3.reflectionBlurs == 10 && t3.filterCopies == 0, what);
        std::snprintf(what, sizeof(what), "without DLSS, the tone pass drawn for the focus views over the eye's screen (%llu "
                      "times): the left edge's corners against its middle %.2f (left) and %.2f (right)", t3.toneEyeScreens,
                      edge[0], edge[1]);
        check(t3.toneEyeScreens >= 10 && edge[0] > 0.85 && edge[1] > 0.85, what);  // 0.67 / 0.70 with a vignette of its own
        }
        bool inside = recorded;
        for (int e = 0; e < 2 && inside; ++e)
            inside = lastRecord.focusTan[e][0] >= lastRecord.outerTan[e][0] - 1e-5f &&
                     lastRecord.focusTan[e][1] <= lastRecord.outerTan[e][1] + 1e-5f &&
                     lastRecord.focusTan[e][2] <= lastRecord.outerTan[e][2] + 1e-5f &&
                     lastRecord.focusTan[e][3] >= lastRecord.outerTan[e][3] - 1e-5f &&
                     lastRecord.focusTan[e][1] - lastRecord.focusTan[e][0] <
                         0.5f * (lastRecord.outerTan[e][1] - lastRecord.outerTan[e][0]);
        std::snprintf(what, sizeof(what), "the record: each focus view's tangents inside its eye's (left eye %.3f..%.3f of "
                      "%.3f..%.3f), the box 40%% wide", lastRecord.focusTan[0][0], lastRecord.focusTan[0][1],
                      lastRecord.outerTan[0][0], lastRecord.outerTan[0][1]);
        check(inside, what);
    }
    {  // round 3: a live change within the twins' capacity
        std::snprintf(what, sizeof(what), "three live steps to smaller focus views and box: %llu resized within their twins, "
                      "%llu made again (none), the focus views now %dx%d (62x46 asked), the atlas in %d of 4 frames after it: "
                      "the right focus view %.4f x %.4f of it",
                      tSoftEnd.focusResizes - tSoft.focusResizes, tSoftEnd.focusRemakes - tSoft.focusRemakes,
                      tSoftEnd.focusSize[0], tSoftEnd.focusSize[1], atlases3, lastUv3[3][2], lastUv3[3][3]);
        const float aw = 2 * std::max(192.0f, 62.0f), ah = 2 * std::max(144.0f, 46.0f);
        check(tSoftEnd.focusResizes - tSoft.focusResizes == 3 && tSoftEnd.focusRemakes == tSoft.focusRemakes &&
                  tSoftEnd.focusSize[0] == 62 && tSoftEnd.focusSize[1] == 46 && atlases3 >= 3 &&
                  std::fabs(lastUv3[3][2] - 62 / aw) < 1e-5f && std::fabs(lastUv3[3][3] - 46 / ah) < 1e-5f,
              what);
        // Every gate after it exactly as after making everything again at the same sizes (the way before): depth,
        // G-buffer, velocity, light, stage, tone and the composition. What the live change keeps is what remaking gives.
        const acc::ApiFocusTotals& a = tSoftEnd;
        const acc::ApiFocusTotals& b = tHardEnd;
        int differ = 0;
        const auto same = [&](double x, double y) {
            if (std::fabs(x - y) > 1e-9)
                ++differ;
        };
        for (int e = 0; e < 2; ++e) {
            same(a.lastAgree[e], b.lastAgree[e]);
            same(a.lastBest[e][0], b.lastBest[e][0]);
            same(a.lastBest[e][1], b.lastBest[e][1]);
            same(a.lastVelocityAgree[e], b.lastVelocityAgree[e]);
            same(a.lastVelocityRatio[e][0], b.lastVelocityRatio[e][0]);
            same(a.lastVelocityRatio[e][1], b.lastVelocityRatio[e][1]);
            same(a.lastLightAgree[e], b.lastLightAgree[e]);
            same(a.lastLightRatio[e], b.lastLightRatio[e]);
            same(a.lastTonePointAgree[e], b.lastTonePointAgree[e]);
            same(a.lastToneRatio[e], b.lastToneRatio[e]);
            same(a.lastComposeSame[e], b.lastComposeSame[e]);
            for (int k = 0; k < 8; ++k)
                same(a.lastTargetAgree[k][e], b.lastTargetAgree[k][e]);
        }
        same(a.lastStageWorst, b.lastStageWorst);
        same(a.gbufferTargets, b.gbufferTargets);
        same(a.stageTargets, b.stageTargets);
        std::snprintf(what, sizeof(what), "after the live change every gate is as after remaking everything at the same size "
                      "(%llu and %llu gates; %d values differ): depth %.2f%% / %.2f%% (remade %.2f%% / %.2f%%), light %.2f%% / "
                      "%.2f%% (%.2f%% / %.2f%%), tone %.2f%% / %.2f%% (%.2f%% / %.2f%%), compose %.2f%% / %.2f%% (%.2f%% / "
                      "%.2f%%); remade once (%llu)",
                      a.gates - tSoft.gates, b.gates - tHard.gates, differ, a.lastAgree[0] * 100, a.lastAgree[1] * 100,
                      b.lastAgree[0] * 100, b.lastAgree[1] * 100, a.lastLightAgree[0] * 100, a.lastLightAgree[1] * 100,
                      b.lastLightAgree[0] * 100, b.lastLightAgree[1] * 100, a.lastTonePointAgree[0] * 100,
                      a.lastTonePointAgree[1] * 100, b.lastTonePointAgree[0] * 100, b.lastTonePointAgree[1] * 100,
                      a.lastComposeSame[0] * 100, a.lastComposeSame[1] * 100, b.lastComposeSame[0] * 100,
                      b.lastComposeSame[1] * 100, b.focusRemakes - tHard.focusRemakes);
        check(a.gates >= tSoft.gates + 3 && b.gates >= tHard.gates + 3 && b.focusRemakes == tHard.focusRemakes + 1 &&
                  differ == 0 && a.lastComposeSame[0] > 0.99 && a.lastComposeSame[1] > 0.99,
              what);
    }
    acc::api_focus_stop();
    {  // step 8's GPU timer on its own: sections timed in sampled frames, the frame's period in every frame
        simqvfr::D3D11SectionTimer timer;
        const bool started = timer.start(device.Get(), 2, 8);
        D3D11_TEXTURE2D_DESC timedDesc = {256, 256, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
        ComPtr<ID3D11Texture2D> timedTex;
        ComPtr<ID3D11RenderTargetView> timedRtv;
        device->CreateTexture2D(&timedDesc, nullptr, &timedTex);
        device->CreateRenderTargetView(timedTex.Get(), nullptr, &timedRtv);
        const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
        for (int f = 0; f < 12; ++f) {
            timer.frame(context.Get(), f != 5);
            for (int i = 0; i < 12; ++i) {  // 12 pieces, 8 stamped: 4 counted as not timed
                simqvfr::D3D11SectionTimer::Scope timed(timer, context.Get(), i % 3, i % 2 ? "odd" : "even");
                context->ClearRenderTargetView(timedRtv.Get(), grey);
            }
            context->Flush();
            Sleep(5);
        }
        for (int f = 0; f < 8; ++f) {  // the last frames read back
            timer.frame(context.Get(), false, 1);  // an A/B's other group
            context->Flush();
            Sleep(5);
        }
        const simqvfr::D3D11SectionTimer::Report r = timer.take();
        std::snprintf(what, sizeof(what), "the GPU section timer: %u frames read, %u sampled; per sampled frame %.0f / %.0f / %.0f "
                      "pieces in sections 0-2, %.0f not timed, %zu labels; period %.3f ms; groups %u / %u frames", r.frames, r.sampled,
                      r.count[0], r.count[1], r.count[2], r.capped, r.labels.size(), r.periodMs, r.groupFrames[0], r.groupFrames[1]);
        check(started && r.frames >= 16 && r.sampled >= 4 && r.sampled <= 6 && r.count[0] + r.count[1] + r.count[2] == 8 &&
                  r.capped == 4 && r.labels.size() >= 2 && r.labels.size() <= 6 && r.ms[0] >= 0 && r.groupFrames[1] >= 4 &&
                  r.groupFrames[0] >= 4,
              what);
        timer.stop();
    }
    std::printf("%s\n", failures ? "acc_api_focus_test: FAILED" : "acc_api_focus_test: all passed");
    return failures ? 1 : 0;
}
