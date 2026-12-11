// ACC's focus chain under lowered graphics settings, offline (games/acc/api_focus.h with [experiment]
// acc_settings_trace's ledger, api_focus_trace.h): a miniature UE frame on a WARP device through the real context hooks
// (two-eye prepass, each eye's HZB, base pass, velocity, per eye a shadow mask, the sun light reading it, AO,
// reflections; translucency, the output pass, each eye's tone mapping at its size with a 3D LUT: ACC composed, its DLSS
// off), and variants of it shaped like what a lower setting does: scene colour R11G11B10_FLOAT, no shadow mask pass, no
// velocity pass, no reflection pass, no AO pass, a planar mirror View at 1024 and 4096 wide, a 10-bit final target, no
// gap between the eyes, and the 10-bit final target with 8-bit eye images submitted. Each variant runs in a process of
// its own (`acc_settings_variants_test <variant> [off]`) and reports the chain steps its ledger claimed and missed and
// the near misses it logged; its pass record is replayed (tests/acc_replay_kit.h) against the roles the live code wrote.
// The baseline must claim every step; so must the variants the settings resilience fixes take (scene-r11g11b10:
// [experiment] acc_scene_colour_any_format; tone-10bit, tone-10bit-eyes8: acc_tone_any_final_format) with the fixes on,
// and with them off (`off`) they must still show the miss they had. The others are expected suspects: reported, not
// failed (a crash fails).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "acc_replay_kit.h"
#include "games/acc/api_focus.h"
#include "games/acc/api_focus_trace.h"
#include "games/acc/focus_view.h"
#include "games/acc/pass_classify.h"
#include "games/acc/room_plan.h"
#include "games/acc/settings_trace.h"

using Microsoft::WRL::ComPtr;
namespace fv = acc::focus_view;
namespace pc = acc::pass_classify;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}

struct Variant {
    const char* name;
    const char* what;
};
const Variant kVariants[] = {
    {"baseline", "Epic-like: scene colour R16G16B16A16_FLOAT, every pass"},
    {"scene-r11g11b10", "scene colour R11G11B10_FLOAT instead of R16G16B16A16_FLOAT"},
    {"no-shadow-mask", "no shadow mask pass"},
    {"no-velocity", "no velocity pass"},
    {"no-reflections", "no reflection (tracing) pass"},
    {"no-ao", "no AO pass"},
    {"mirror-1024", "a planar mirror View 1024 wide (ACC's pixels, scaled to the rig) before the eyes"},
    {"mirror-4096", "a planar mirror View 4096 wide (ACC's pixels, scaled to the rig) before the eyes"},
    {"tone-10bit", "the final (tone) target R10G10B10A2_UNORM"},
    {"tone-10bit-eyes8", "the final (tone) target R10G10B10A2_UNORM, the eyes submitted in 8-bit B8G8R8A8 images"},
    {"zero-gap", "no gap between the eyes (the right eye at x = W)"},
    {"taa-no-gap", "AA at TAA: the final (tone) image two eyes wide with no gap, the right eye at x = W"},
    // ACC without its DLSS, the room offered by the layer (phase 5): its eyes' Views and targets the offer (room factor x
    // the periphery), the cut drawing the eyes at the periphery's size in the corner, the focus views drawn through MVR
    // (Sim-QVFR's own instancing on WARP) into the room beside them
    {"room-fxaa", "no DLSS, the layer's room: periphery 128x96, focus 78x60, each eye's final image its own target"},
    {"room-taa", "no DLSS, the layer's room, AA at TAA: the final image two eyes wide with no gap"},
    {"room-fxaa-150x80", "no DLSS, the layer's room: periphery 192x144 (150%), focus 62x48 (80%)"},
    {"room-fxaa-250x40", "no DLSS, the layer's room: periphery 320x240 (250%), focus 31x24 (40%)"},
    // FSR (ACC's own, DLSS off): its eyes drawn at FSR's render size, tone-mapped there, upscaled by a compute pass to
    // the size offered (the left eye into a texture of its own, the right into a pair-wide one at x = the eye), then
    // sharpened into the final image two eyes wide with no gap (accset2 capture 26888 passes 1231-1234, 1264-1267)
    {"room-fsr-quality", "no DLSS, FSR at 67%: the layer's room, eyes rendered at 67% of the offer, upscaled and sharpened"},
    {"room-fsr-performance", "no DLSS, FSR at 50%: the layer's room, eyes rendered at 50% of the offer, upscaled and sharpened"},
    // Phase 6 (accset5): the real FSR's EASU constants (AMD's FsrEasuConOffset: con0 = the input viewport over the
    // output, 0.5 x that - 0.5 + the input's x; con1 = 1 / the input texture's size), and a right-eye post pass that
    // clamps to UE's UVViewportMin / UVViewportMax (X1/BW = 0.5 beside the eye's maximum). Each also run without
    // acc_cut_uv_rewrite (-nouv): its eyes must then differ from the run without the room (the break accset4 saw).
    {"room-fsr-ratios", "no DLSS, FSR at 67% with the real EASU constants (ratios to the output), acc_cut_uv_rewrite on"},
    {"room-fsr-ratios-nouv", "no DLSS, FSR at 67% with the real EASU constants, acc_cut_uv_rewrite off (the break)"},
    {"room-fxaa-uvrect", "no DLSS, the room, each eye's tone pass clamping to its UV rectangle, acc_cut_uv_rewrite on"},
    {"room-fxaa-uvrect-nouv", "no DLSS, the room, the tone pass clamping to its UV rectangle, acc_cut_uv_rewrite off (the break)"},
    // Phase 7 (accset6): FSR at accset5's own proportions (room 4.02 at FSR's 67%: the focus pair 1.9 peripheries wide),
    // the rest of the eye targets filled with a marker colour each frame (the eyes handed over must hold none of it)
    {"room-fsr-ratios-real", "FSR 67%, the room at 4.02 (accset5's), marker colour outside the drawn eye, acc_cut_uv_rewrite on"},
    {"room-fsr-ratios-real-nouv", "FSR 67%, the room at 4.02, marker colour outside the drawn eye, acc_cut_uv_rewrite off"},
    // ACC's mirror at its lowest quality: its View drawn on alternate frames into the eye depth and left bound in the
    // pixel stage while the main view's depth-only prepass runs (accset5 launch 1 step 3), with acc_mirror_stale_view on
    // and off
    {"mirror-stale", "a mirror View on alternate frames left in the pixel stage over the prepass, acc_mirror_stale_view on"},
    {"mirror-stale-nofix", "a mirror View on alternate frames left in the pixel stage over the prepass, acc_mirror_stale_view off"},
};
// The variants the fixes take: with them on every step claimed, with them off these steps missed.
struct Fixed {
    const char* name;
    std::vector<std::string> missedOff;
};
const Fixed kFixed[] = {
    {"scene-r11g11b10", {"sunlight"}},
    {"tone-10bit", {"tone L", "tone R", "record", "atlas"}},
    {"tone-10bit-eyes8", {"tone L", "tone R", "record", "atlas"}},
    {"taa-no-gap", {"tone L", "tone R", "record", "atlas"}},
    {"room-taa", {"tone L", "tone R", "record", "atlas"}},
};
const Fixed* fixed_of(const char* name) {
    for (const Fixed& f : kFixed)
        if (std::strcmp(f.name, name) == 0)
            return &f;
    return nullptr;
}

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors))) {
        std::printf("compile %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

constexpr const char* kShaders = R"(
cbuffer Pad : register(b0) { float4 Unused; };
cbuffer View : register(b1) { row_major float4x4 TranslatedWorldToClip; float4 ViewRest[191]; float4 WidthShare; };
cbuffer InstancedView : register(b2) { row_major float4x4 InstancedTranslatedWorldToClip; float4 InstancedRest[191]; float4 InstancedWidthShare; };
static const float3 kPoints[9] = {
    float3(-400, -400, 10), float3(0, 400, 10), float3(400, -400, 10),
    float3(-1, -1, 3), float3(-1, 1, 3), float3(1, 1, 3),
    float3(-1, -1, 3), float3(1, 1, 3), float3(1, -1, 3) };
struct VOut { float4 pos : SV_Position; float2 clip : SV_ClipDistance0; nointerpolation float3 colour : COLOUR; float2 ndc : NDC; };
VOut vs(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    VOut o;
    uint eye = instance % 2;
    float4 c = mul(float4(kPoints[vertex], 1), eye == 0 ? TranslatedWorldToClip : InstancedTranslatedWorldToClip);
    o.clip = float2(c.x + c.w, -c.x + c.w);
    o.ndc = c.xy / c.w;  // (the eye's own screen: a picture across it, the same however it is drawn)
    float s = WidthShare.y;
    c.x = c.x * s / 2 + (eye == 0 ? -1 : 1) * (1 - s / 2) * c.w;
    o.pos = c;
    o.colour = vertex < 3 ? float3(0.2, 0.4, 0.6) : float3(0.9, 0.1, 0.3);
    return o;
}
float4 ps_one(float4 pos : SV_Position) : SV_Target { return 1; }
struct GBuffer { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; };
GBuffer ps_base(VOut i) {
    GBuffer g;
    g.a = float4(i.colour * 0.2 + float3(saturate(i.ndc.x * 0.5 + 0.5), saturate(i.ndc.y * 0.5 + 0.5), 0) * 0.3, 1);
    g.b = float4(i.colour.bgr, 0.5);
    g.c = float4(0.5, 0.5, 0.5, 1);
    return g;
}
float4 ps_velocity(VOut i) : SV_Target { return float4(0.5, 0.5, 0.5, 0.5); }
cbuffer DrawRect : register(b0) { float4 PosScaleBias; float4 InvTargetSize; };
float4 vs_rect(uint vertex : SV_VertexID) : SV_Position {
    float2 uv = float2(vertex == 1 ? 2 : 0, vertex == 2 ? 2 : 0);
    float2 px = PosScaleBias.zw + uv * PosScaleBias.xy;
    return float4(px.x * InvTargetSize.x * 2 - 1, 1 - px.y * InvTargetSize.y * 2, 0, 1);
}
float4 ps_mask(float4 pos : SV_Position) : SV_Target { return float4(0.8, 0.8, 0.8, 1); }
Texture2D<float> SceneDepth : register(t2);
Texture2D<float4> ShadowMask : register(t8);
float4 ps_sun(float4 pos : SV_Position) : SV_Target {
    float d = SceneDepth.Load(int3(pos.xy, 0));
    return float4(ShadowMask.Load(int3(pos.xy, 0)).rgb * 0.1 + d * float3(3, 1.5, 0.5), 1);  // (the depth's picture)
}
Texture2D<float> Hzb : register(t2);
float4 ps_ao(float4 pos : SV_Position) : SV_Target { return Hzb.Load(int3(0, 0, 0)) * 0.5 + 0.25; }
float4 ps_trace(float4 pos : SV_Position) : SV_Target {
    float2 uv = (pos.xy - ViewRest[125].xy) / ViewRest[126].xy;
    return float4(0.2 + 0.6 * uv.x, 0.2 + 0.6 * uv.y, 0.5 + Hzb.Load(int3(0, 0, 0)) * 0.01, 1);
}
cbuffer HzbBuild : register(b0) { float4 HzbRect; float4 HzbUv; };
Texture2D<float> HzbDepth : register(t0);
RWTexture2D<float> HzbOut : register(u0);
[numthreads(8, 8, 1)] void cs_hzb(uint3 id : SV_DispatchThreadID) {
    if (id.x * 2 >= (uint)HzbRect.x || id.y * 2 >= (uint)HzbRect.y)
        return;
    int2 p = int2(HzbRect.z + id.x * 2, id.y * 2);
    HzbOut[id.xy] = max(HzbDepth.Load(int3(p, 0)), HzbDepth.Load(int3(p + 1, 0)));
}
cbuffer PostRect : register(b1) { float4 PostPosScaleBias; float4 PostUvScaleBias; float4 PostInvSizes; };
cbuffer ToneParams : register(b0) { float4 ToneClamp; float4 ToneUvRect; };
struct PostOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
PostOut vs_post_rect(uint vertex : SV_VertexID) {
    float2 c = float2(vertex == 1 ? 2 : 0, vertex == 2 ? 2 : 0);
    PostOut o;
    float2 px = PostPosScaleBias.zw + c * PostPosScaleBias.xy;
    o.pos = float4(px * PostInvSizes.xy * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = (PostUvScaleBias.zw + c * PostUvScaleBias.xy) * PostInvSizes.zw;
    return o;
}
Texture2D<float4> PostColour : register(t0);
Texture2D<float4> PostBloom : register(t1);
Texture3D<float4> Lut : register(t2);
SamplerState PostSampler : register(s0);
float4 ps_tone(PostOut i) : SV_Target {
    float3 c = PostColour.SampleLevel(PostSampler, min(i.uv, ToneClamp.xy), 0).rgb +
               PostBloom.SampleLevel(PostSampler, min(i.uv, ToneClamp.zw), 0).rgb * 0.5;
    c = Lut.SampleLevel(PostSampler, saturate(c / (1 + c)), 0).rgb * 0.5 + c / (1 + c) * 0.5;
    return float4(c, 1);
}
// A post pass that clamps its reads to the eye's UV rectangle (UE's UVViewportMin, UVViewportMax)
float4 ps_tone_uv(PostOut i) : SV_Target {
    const float2 uv = clamp(i.uv, ToneUvRect.xy, ToneUvRect.zw);
    float3 c = PostColour.SampleLevel(PostSampler, uv, 0).rgb + PostBloom.SampleLevel(PostSampler, uv, 0).rgb * 0.5;
    c = Lut.SampleLevel(PostSampler, saturate(c / (1 + c)), 0).rgb * 0.5 + c / (1 + c) * 0.5;
    return float4(c, 1);
}
// FSR's upscale (EASU's place): the eye's rectangle of the input onto the output's, bilinear
cbuffer Easu : register(b0) { float4 EasuIn; float4 EasuInvTex; float4 EasuOut; };
Texture2D<float4> EasuInput : register(t0);
RWTexture2D<float4> EasuOutput : register(u0);
[numthreads(8, 8, 1)] void cs_easu(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)EasuOut.z || id.y >= (uint)EasuOut.w)
        return;
    const float2 uv = (EasuIn.xy + (id.xy + 0.5) * EasuIn.zw / EasuOut.zw) * EasuInvTex.xy;
    EasuOutput[uint2(EasuOut.x + id.x, EasuOut.y + id.y)] = EasuInput.SampleLevel(PostSampler, uv, 0);
}
// The real EASU's constants (FsrEasuConOffset): EasuIn = con0 (input viewport / output, 0.5 x that - 0.5 + the input's
// x), EasuInvTex = con1 (1 / the input's size); the output pixel's input position pp = ip x con0.xy + con0.zw
[numthreads(8, 8, 1)] void cs_easu_ratio(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)EasuOut.z || id.y >= (uint)EasuOut.w)
        return;
    const float2 pp = float2(id.xy) * EasuIn.xy + EasuIn.zw;
    EasuOutput[uint2(EasuOut.x + id.x, EasuOut.y + id.y)] = EasuInput.SampleLevel(PostSampler, (pp + 0.5) * EasuInvTex.xy, 0);
}
// FSR's sharpen (RCAS's place): the upscaled eye into the final image, by UE's DrawRectangle
float4 ps_rcas(PostOut i) : SV_Target { return float4(PostColour.SampleLevel(PostSampler, i.uv, 0).rgb, 1); }
)";

void fill_view(float* f, int floats, double ox, float rectX, float w, float h, float bw, float bh, float share) {
    std::memset(f, 0, floats * 4);
    fv::detail::M4 p;
    p.m[0][0] = 0.8;
    p.m[1][1] = 1.0;
    p.m[2][0] = ox;
    p.m[2][3] = 1;
    p.m[3][2] = 1.0;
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
    fv::detail::set4(f, 140, 1 / (std::ceil(w / 8) * 8), 1 / (std::ceil(h / 8) * 8), 0, 0);
    f[195 * 4 + 1] = share;
}

std::string field(const std::vector<acc::settings_trace::Field>& f, const char* name) {
    for (const auto& x : f)
        if (x.name == name)
            return x.value;
    return "";
}
uint64_t count(const std::vector<acc::settings_trace::Field>& f, const char* name) {
    return std::strtoull(field(f, name).c_str(), nullptr, 10);
}

// The chain steps the ledger of the last frame claims.
std::vector<std::pair<std::string, bool>> ledger_steps(const std::vector<acc::settings_trace::Field>& f) {
    return {{"eye views", field(f, "views") == "1,1"},
            {"prepass", count(f, "prepass") > 0},
            {"hzb", count(f, "hzbBuilds") > 0 && field(f, "hzbs").rfind("0@", 0) != 0},
            {"base", count(f, "base") > 0},
            {"velocity", count(f, "velocity") > 0},
            {"mask", count(f, "mask") > 0},
            {"sunlight", count(f, "sunLight") > 0},
            {"ao", count(f, "aoResamples") > 0},
            {"trace", count(f, "traceDraws") > 0},
            {"translucent", count(f, "translucent") > 0},
            {"scene end", field(f, "sceneEnd") != "none"},
            {"dlaa", field(f, "dlaaRan") == "yes"},
            {"tone L", field(f, "tone").rfind("1,", 0) == 0},
            {"tone R", field(f, "tone").size() == 3 && field(f, "tone")[2] == '1'},
            {"record", field(f, "record") == "yes"},
            {"atlas", field(f, "atlas") == "yes"}};
}

// ---- one variant, in this process ----------------------------------------------------------------------------------
int run_variant(const std::string& name, bool fixesOff) {
    const bool r11 = name == "scene-r11g11b10", noMask = name == "no-shadow-mask", noVelocity = name == "no-velocity",
               noTrace = name == "no-reflections", noAo = name == "no-ao", eyes8 = name == "tone-10bit-eyes8",
               tone10 = name == "tone-10bit" || eyes8, zeroGap = name == "zero-gap";
    const bool fsrRatios = name.rfind("room-fsr-ratios", 0) == 0, uvRect = name.rfind("room-fxaa-uvrect", 0) == 0,
               noUv = name.find("-nouv") != std::string::npos;
    const double fsrRatio = name.rfind("room-fsr-quality", 0) == 0 || fsrRatios ? 0.67
                            : name.rfind("room-fsr-performance", 0) == 0      ? 0.5
                                                                              : 0.0;
    // AA at TAA: the final image two eyes wide with no gap; the layer's room without ACC's DLSS (room-*), and its
    // periphery x focus combination
    const bool noGapFinal = name == "taa-no-gap" || name == "room-taa",
               room = name.rfind("room-", 0) == 0 && name.find("-noroom") == std::string::npos;
    float peripheryW = 128, peripheryH = 96, focusW = 78, focusH = 60;
    const bool realRoom = name.find("-real") != std::string::npos;  // (accset5's room 4.02 at FSR's 67%)
    if (realRoom) {
        focusW = 246;
        focusH = 184;
    }
    if (name.find("-150x80") != std::string::npos) {
        peripheryW = 192, peripheryH = 144, focusW = 62, focusH = 48;
    } else if (name.find("-250x40") != std::string::npos) {
        peripheryW = 320, peripheryH = 240, focusW = 31, focusH = 24;
    }
    // the room factor as the adapter offers it (adapter.cpp room_factor): the focus pair beside the eyes, its height
    // (and at least what the room needs in pixels: the rig's small eyes make room_x's 16-pixel steps count, which at ACC's
    // sizes the formula's margins cover; the adapter logs the pixel check at views_offered)
    double roomFactor =
        room ? std::ceil(std::max(1.0 + 1.05 * focusW / peripheryW + 0.01, 1.05 * focusH / peripheryH) * 100) / 100 : 1.0;
    // (FSR: the room is in its render-size targets, the eyes cut to the periphery at that size: the offer divided by its
    // ratio, as the adapter offers it when ACC launches with FSR on)
    const double renderShare = fsrRatio > 0 ? fsrRatio : 1.0;
    if (fsrRatio > 0)
        roomFactor = std::ceil(std::max(1.0 + 1.05 * focusW / (peripheryW * renderShare) + 0.01, 1.05 * focusH / (peripheryH * renderShare)) * 100) / 100;
    if (room)
        while (acc::room_x(static_cast<int>(std::round(peripheryW * renderShare)), 2 + 16) + 2 * static_cast<int>(focusW) + 2 >
               2 * static_cast<int>(std::round(peripheryW * renderShare * roomFactor)) + 4)  // (plan_focus_size's margin 16; the rig's targets 2W + 4)
            roomFactor += 0.01;
    const bool mirrorStale = name.rfind("mirror-stale", 0) == 0;
    const int mirror = name == "mirror-1024" || mirrorStale ? 1024 : name == "mirror-4096" ? 4096 : 0;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    // Phase 8 (S2a): Direct3D's debug layer where this machine has it (Windows' Graphics Tools), its info queue read after
    // the frames: every error and corruption message printed (D3DMSG) and failed by the parent
    bool debugLayer = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG, &level, 1,
                                                  D3D11_SDK_VERSION, &device, nullptr, &context));
    if (!debugLayer &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &context))) {
        std::printf("SETUP no WARP device\n");
        return 3;
    }
    ComPtr<ID3D11InfoQueue> infoQueue;
    if (debugLayer)
        debugLayer = SUCCEEDED(device.As(&infoQueue));
    bool debugSelf = false;
    if (debugLayer) {  // its self-check: a copy between two formats' families (what refused the focus image) is reported
        D3D11_TEXTURE2D_DESC a = {8, 8, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        ComPtr<ID3D11Texture2D> ta, tb;
        device->CreateTexture2D(&a, nullptr, &ta);
        a.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        device->CreateTexture2D(&a, nullptr, &tb);
        infoQueue->ClearStoredMessages();
        context->CopyResource(tb.Get(), ta.Get());
        debugSelf = infoQueue->GetNumStoredMessages() > 0;
        infoQueue->ClearStoredMessages();
    }
    std::printf("DEBUGLAYER %s\n", !debugLayer ? "not available on this machine (Graphics Tools not installed)"
                                   : debugSelf ? "on" : "on, but its self-check saw no message");
    // ACC's settings files as this variant would have them (only their graphics keys reach the log)
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::filesystem::path dir = std::filesystem::path(tmp) / (L"simqvfr-acc-variant-" + std::wstring(name.begin(), name.end()));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    {
        std::ofstream m(dir / L"menuSettings.json", std::ios::binary | std::ios::trunc);
        m << "{\"graphicOptions\": {\"lastLoadedPresetName\": \"" << name << "\", \"dLSSEnable\": false},\r\n"
          << "\"customGraphicOptions\": {\"shadowQuality\": " << (noMask ? 0 : 3) << ", \"postProcessQuality\": "
          << (tone10 ? 1 : 3) << ", \"mirrorsResolution\": " << (mirror ? mirror : 1024) << "},\r\n"
          << "\"texCap\": 0, \"texDDS\": 1, \"texMips\": 1}";
    }
    acc::settings_trace::Files files;
    files.menu = (dir / L"menuSettings.json").wstring();
    acc::focus_trace::set_files_for_test(files);
    {  // the trace by its key, as the game's ini sets it (api_focus_config reads it once a process)
        std::ofstream ini(dir / L"trace.ini", std::ios::binary | std::ios::trunc);
        ini << "[experiment]\r\nacc_settings_trace=" << (name.find("-nodiag") != std::string::npos ? 0 : 1) << "\r\n";
    }
    acc::focus_trace::configure((dir / L"trace.ini").c_str());
    acc::settings_trace::clear_recent_lines();

    acc::ApiFocusConfig config;
    config.on = true;
    config.composed = true;
    config.box = 0.5;
    config.density = 1.0;
    config.dlaaEvaluate = false;
    config.gaze = true;
    config.traceHybrid = false;
    config.gpuTimingEvery = 0;
    if (room) {  // MVR as the package runs it (api_focus_config: acc_mvr=1), Sim-QVFR's instancing (no NVAPI on WARP)
        {
            std::ofstream ini(dir / L"mvr.ini", std::ios::binary | std::ios::trunc);
            ini << "[experiment]\r\nacc_settings_trace=" << (name.find("-nodiag") != std::string::npos ? 0 : 1)
                << "\r\nacc_mvr=1\r\nacc_mvr_software=1\r\n";
        }
        (void)acc::api_focus_config((dir / L"mvr.ini").c_str());
        config.shaders = true;  // (the vertex shaders' code kept at creation: their twins)
    }
    config.sceneColourAnyFormat = !fixesOff;
    config.toneAnyFinalFormat = !fixesOff;
    config.toneNoGapTarget = !fixesOff;
    config.toneSingleClaim = !fixesOff;
    config.cutUvRewrite = !fixesOff && !noUv;  // (phase 6: acc_cut_uv_rewrite, off for the -nouv runs)
    config.mirrorStaleView = !fixesOff && name.find("-nofix") == std::string::npos;  // (phase 7: acc_mirror_stale_view)
    config.dlaaOutputFormat = !fixesOff;  // (phase 8: acc_dlaa_output_format)
    if (!acc::api_focus_start(device.Get(), config)) {
        std::printf("SETUP api_focus_start failed\n");
        return 3;
    }
    // ACC's own way (2026-12-02 06:59:43): its first OpenXR session ends and another starts; the trace stays on (it went
    // off for the whole second session of the real run, its keys cleared at the first session's end)
    acc::api_focus_stop();
    const bool keptAfterStop = acc::focus_trace::wanted_for_test();
    if (!acc::api_focus_start(device.Get(), config)) {
        std::printf("SETUP api_focus_start failed (the second session)\n");
        return 3;
    }
    std::printf("RESTART trace on %d, key kept %d\n", acc::focus_trace::on ? 1 : 0, keptAfterStop ? 1 : 0);
    if (room) {  // the room the layer offered (adapter.cpp views_offered -> set_room)
        acc::api_focus_set_room(roomFactor);
        acc::api_focus_set_room_no_dlss(true);
    }
    acc::api_focus_set_layout(static_cast<int>(focusW), static_cast<int>(focusH), 0.4, 0.45);

    // the eyes as ACC draws them: the size offered (the periphery x the room factor)
    // (FSR: the offered size O, ACC's eyes drawn at its render size, FSR's ratio of it)
    const float offerW = std::round(peripheryW * static_cast<float>(roomFactor)), offerH = std::round(peripheryH * static_cast<float>(roomFactor));
    const float w = fsrRatio > 0 ? std::round(offerW * static_cast<float>(fsrRatio)) : offerW,
                h = fsrRatio > 0 ? std::round(offerH * static_cast<float>(fsrRatio)) : offerH, gap = zeroGap ? 0.0f : 2.0f;
    const float bw = 2 * w + (zeroGap ? 0 : 4), bh = h + 3, share = static_cast<float>(2 * w / (2 * w + gap));
    const auto ps_of = [&](const char* entry, ComPtr<ID3D11PixelShader>& out) {
        const ComPtr<ID3DBlob> c = compile(kShaders, entry, "ps_5_0");
        return c && SUCCEEDED(device->CreatePixelShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &out));
    };
    ComPtr<ID3D11VertexShader> vs, rectVs, postVs;
    ComPtr<ID3D11PixelShader> psOne, psBase, psVelocity, psMask, psSun, psAo, psTrace, psTone, psToneUv;
    ComPtr<ID3D11ComputeShader> hzbCs, easuCs, easuRatioCs;
    ComPtr<ID3D11PixelShader> psRcas;
    {
        const ComPtr<ID3DBlob> a = compile(kShaders, "vs", "vs_5_0"), b = compile(kShaders, "vs_rect", "vs_5_0"),
                               c = compile(kShaders, "vs_post_rect", "vs_5_0"), d = compile(kShaders, "cs_hzb", "cs_5_0");
        if (!a || !b || !c || !d)
            return 3;
        device->CreateVertexShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &vs);
        device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &rectVs);
        device->CreateVertexShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &postVs);
        device->CreateComputeShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &hzbCs);
        if (const ComPtr<ID3DBlob> ez = compile(kShaders, "cs_easu", "cs_5_0"))
            device->CreateComputeShader(ez->GetBufferPointer(), ez->GetBufferSize(), nullptr, &easuCs);
        if (const ComPtr<ID3DBlob> er = compile(kShaders, "cs_easu_ratio", "cs_5_0"))
            device->CreateComputeShader(er->GetBufferPointer(), er->GetBufferSize(), nullptr, &easuRatioCs);
        if (!ps_of("ps_tone_uv", psToneUv))
            return 3;
        if (!ps_of("ps_rcas", psRcas))
            return 3;
        if (!ps_of("ps_one", psOne) || !ps_of("ps_base", psBase) || !ps_of("ps_velocity", psVelocity) || !ps_of("ps_mask", psMask) ||
            !ps_of("ps_sun", psSun) || !ps_of("ps_ao", psAo) || !ps_of("ps_trace", psTrace) || !ps_of("ps_tone", psTone))
            return 3;
    }
    D3D11_BUFFER_DESC bd = {8192, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> view, instanced, pad, mirrorView, rectParams, hzbParams, postRect, toneParams;
    device->CreateBuffer(&bd, nullptr, &view);
    device->CreateBuffer(&bd, nullptr, &mirrorView);
    bd.ByteWidth = 4096;
    device->CreateBuffer(&bd, nullptr, &instanced);
    bd.ByteWidth = 256;
    for (ID3D11Buffer** b : {pad.GetAddressOf(), rectParams.GetAddressOf(), hzbParams.GetAddressOf(), postRect.GetAddressOf(),
                             toneParams.GetAddressOf()})
        device->CreateBuffer(&bd, nullptr, b);
    // The eye depth (typeless: a depth view and a read-only one beside a shader resource view, as UE binds it)
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv, dsvRead;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    {
        D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(bw), static_cast<UINT>(bh), 1, 1, DXGI_FORMAT_R32_TYPELESS, {1, 0},
                                   D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        device->CreateTexture2D(&td, nullptr, &depth);
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depth.Get(), &dd, &dsv);
        dd.Flags = D3D11_DSV_READ_ONLY_DEPTH;
        device->CreateDepthStencilView(depth.Get(), &dd, &dsvRead);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(depth.Get(), &sd, &depthSrv);
    }
    const auto target = [&](DXGI_FORMAT f, UINT tw, UINT th, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11RenderTargetView>& rtv,
                            ComPtr<ID3D11ShaderResourceView>* srv) {
        const D3D11_TEXTURE2D_DESC td = {tw, th, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        device->CreateTexture2D(&td, nullptr, &t);
        device->CreateRenderTargetView(t.Get(), nullptr, &rtv);
        if (srv)
            device->CreateShaderResourceView(t.Get(), nullptr, srv->GetAddressOf());
    };
    const UINT BW = static_cast<UINT>(bw), BH = static_cast<UINT>(bh);
    ComPtr<ID3D11Texture2D> gb[3], velTex, maskTex, aoTex, traceTex, tallTex, outTex, toneTex[2];
    ComPtr<ID3D11RenderTargetView> gbRtv[3], velRtv, maskRtv, aoRtv, traceRtv, tallRtv, outRtv, toneRtv[2];
    ComPtr<ID3D11ShaderResourceView> gbSrv[3], maskSrv, tallSrv;
    target(r11 ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, BW, BH, gb[0], gbRtv[0], &gbSrv[0]);
    target(DXGI_FORMAT_R8G8B8A8_UNORM, BW, BH, gb[1], gbRtv[1], &gbSrv[1]);
    target(DXGI_FORMAT_R8G8B8A8_UNORM, BW, BH, gb[2], gbRtv[2], &gbSrv[2]);
    target(DXGI_FORMAT_R16G16B16A16_UNORM, BW, BH, velTex, velRtv, nullptr);
    target(DXGI_FORMAT_B8G8R8A8_UNORM, BW, BH, maskTex, maskRtv, &maskSrv);
    target(DXGI_FORMAT_R8_UNORM, BW, BH, aoTex, aoRtv, nullptr);
    target(DXGI_FORMAT_R16G16B16A16_FLOAT, BW, BH, traceTex, traceRtv, nullptr);
    target(DXGI_FORMAT_R16G16B16A16_FLOAT, BW, BH + 50, tallTex, tallRtv, &tallSrv);  // ACC's last output: taller
    target(DXGI_FORMAT_R8G8B8A8_UNORM, 64, std::max(128u, BH + 30), outTex, outRtv, nullptr);  // the first output-size pass
    for (int e = 0; e < 2; ++e)
        target(tone10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM, BW, BH, toneTex[e], toneRtv[e], nullptr);
    // FSR: the upscaled left eye (a texture of its own), the right (pair-wide, at x = the eye), the final image
    const UINT OW = static_cast<UINT>(offerW), OH = static_cast<UINT>(offerH);
    ComPtr<ID3D11Texture2D> upTex[2], finalTex;
    ComPtr<ID3D11UnorderedAccessView> upUav[2];
    ComPtr<ID3D11ShaderResourceView> upSrv[2], toneSrv[2];
    ComPtr<ID3D11RenderTargetView> finalRtv;
    ComPtr<ID3D11Buffer> easuParams;
    if (fsrRatio > 0) {
        for (int e = 0; e < 2; ++e) {
            const D3D11_TEXTURE2D_DESC ud = {e == 0 ? OW : 2 * OW, OH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                             D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
            device->CreateTexture2D(&ud, nullptr, &upTex[e]);
            device->CreateUnorderedAccessView(upTex[e].Get(), nullptr, &upUav[e]);
            device->CreateShaderResourceView(upTex[e].Get(), nullptr, &upSrv[e]);
            device->CreateShaderResourceView(toneTex[e].Get(), nullptr, &toneSrv[e]);
        }
        ComPtr<ID3D11ShaderResourceView> unused;
        target(DXGI_FORMAT_B8G8R8A8_UNORM, 2 * OW, OH, finalTex, finalRtv, nullptr);
        D3D11_BUFFER_DESC eb = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        device->CreateBuffer(&eb, nullptr, &easuParams);
    }
    // AA at TAA: one final target for both eyes, two eyes wide with no gap (6186x2484 for 3093-wide eyes in 6192x2484)
    if (noGapFinal) {
        toneTex[1].Reset();
        toneRtv[1].Reset();
        toneTex[0].Reset();
        toneRtv[0].Reset();
        target(DXGI_FORMAT_B8G8R8A8_UNORM, static_cast<UINT>(2 * w), static_cast<UINT>(h), toneTex[0], toneRtv[0], nullptr);
        toneTex[1] = toneTex[0];
        toneRtv[1] = toneRtv[0];
    }
    // tone-10bit-eyes8: the images submitted to xrEndFrame 8-bit (the game's swapchain), the final target 10-bit
    ComPtr<ID3D11Texture2D> eyeImage8[2];
    ComPtr<ID3D11RenderTargetView> eyeImage8Rtv[2];
    if (eyes8)
        for (int e = 0; e < 2; ++e) {
            target(DXGI_FORMAT_B8G8R8A8_UNORM, BW, BH, eyeImage8[e], eyeImage8Rtv[e], nullptr);
            const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
            context->ClearRenderTargetView(eyeImage8Rtv[e].Get(), grey);
        }
    ID3D11Texture2D* lastAtlas = nullptr;
    float lastUv[4][4] = {};
    ComPtr<ID3D11Texture2D> hzbTex[2];
    ComPtr<ID3D11UnorderedAccessView> hzbUav[2];
    ComPtr<ID3D11ShaderResourceView> hzbSrv[2];
    for (int e = 0; e < 2; ++e) {
        const D3D11_TEXTURE2D_DESC hzd = {100, 100, 2, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                          D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        device->CreateTexture2D(&hzd, nullptr, &hzbTex[e]);
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_FLOAT;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(hzbTex[e].Get(), &ud, &hzbUav[e]);
        device->CreateShaderResourceView(hzbTex[e].Get(), nullptr, &hzbSrv[e]);
    }
    ComPtr<ID3D11ShaderResourceView> lutSrv;
    {
        const uint32_t lut[8] = {0xff000000u, 0xff0000ffu, 0xff00ff00u, 0xff00ffffu, 0xffff0000u, 0xffff00ffu, 0xffffff00u, 0xffffffffu};
        const D3D11_TEXTURE3D_DESC ld = {2, 2, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA li = {lut, 8, 16};
        ComPtr<ID3D11Texture3D> lut3;
        device->CreateTexture3D(&ld, &li, &lut3);
        device->CreateShaderResourceView(lut3.Get(), nullptr, &lutSrv);
    }
    ComPtr<ID3D11SamplerState> sampler;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&sd, &sampler);
    }
    ComPtr<ID3D11DepthStencilState> depthWrite, depthEqual, depthOff;
    {
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = TRUE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        ds.DepthFunc = D3D11_COMPARISON_GREATER;
        device->CreateDepthStencilState(&ds, &depthWrite);
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
        device->CreateDepthStencilState(&ds, &depthEqual);
        ds.DepthEnable = FALSE;
        device->CreateDepthStencilState(&ds, &depthOff);
    }
    ComPtr<ID3D11RasterizerState> raster;
    {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = TRUE;
        device->CreateRasterizerState(&rd, &raster);
    }
    // A planar mirror's own View (rect 0,0 of its size, the eye pair's BufferSize, its own projection), drawn
    // two-eye-looking into the eye depth's corner before the eyes, as ACC draws one: its width in ACC's pixels (6928-wide
    // eye targets) scaled to the rig's, its height a quarter of its width.
    const float mirrorW = mirror ? std::max(4.0f, std::round(mirror * bw / 6928.0f)) : 0;
    const float mirrorH = mirror ? std::max(2.0f, std::round(mirror / 4.0f * bh / 2784.0f)) : 0;
    D3D11_MAPPED_SUBRESOURCE m{};
    const auto write = [&](ID3D11Buffer* b, const void* data, size_t bytes) {
        if (SUCCEEDED(context->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, data, bytes);
            context->Unmap(b, 0);
        }
    };
    const int kFrames = 40;
    const uint64_t captureAt = 8;
    acc::focus_trace::capture_for_test(captureAt);
    acc::focus_trace::cb_dump_for_test(captureAt);  // (phase 7: the constant dumps too; -nodiag runs without any)
    for (int frame = 0; frame < kFrames; ++frame) {
        const float g[2][2] = {{0, 0}, {0, 0}};
        const bool gv[2] = {true, true};
        acc::api_focus_set_gaze(g, gv, true);
        if (SUCCEEDED(context->Map(view.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 2048, 0.1, 0, w, h, bw, bh, share);
            context->Unmap(view.Get(), 0);
        }
        if (SUCCEEDED(context->Map(instanced.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            fill_view(static_cast<float*>(m.pData), 1024, -0.1, w + gap, w, h, bw, bh, share);
            context->Unmap(instanced.Get(), 0);
        }
        ID3D11Buffer* cbs[3] = {pad.Get(), view.Get(), instanced.Get()};
        context->RSSetState(raster.Get());
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        const float black[4] = {};
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
        if (mirror && (!mirrorStale || frame % 2 == 1)) {
            if (SUCCEEDED(context->Map(mirrorView.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                fill_view(static_cast<float*>(m.pData), 2048, 0.4, 0, mirrorW, mirrorH, bw, bh, 1.0f);
                context->Unmap(mirrorView.Get(), 0);
            }
            ID3D11Buffer* mirrorCbs[3] = {pad.Get(), mirrorView.Get(), mirrorView.Get()};
            context->VSSetConstantBuffers(0, 3, mirrorCbs);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(nullptr, nullptr, 0);
            context->OMSetDepthStencilState(depthWrite.Get(), 0);
            context->OMSetRenderTargets(0, nullptr, dsv.Get());
            const D3D11_VIEWPORT mvp = {0, 0, mirrorW, mirrorH, 0, 1};
            const D3D11_RECT msc = {0, 0, static_cast<LONG>(mirrorW), static_cast<LONG>(mirrorH)};
            context->RSSetViewports(1, &mvp);
            context->RSSetScissorRects(1, &msc);
            if (mirrorStale)  // (its base pass's View left in the pixel stage)
                context->PSSetConstantBuffers(0, 3, mirrorCbs);
            context->DrawInstanced(9, 2, 0, 0);
            context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
        }
        // the prepass
        const D3D11_VIEWPORT vp = {0, 0, 2 * w + gap, h, 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(2 * w + gap), static_cast<LONG>(h)};
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        context->OMSetDepthStencilState(depthWrite.Get(), 0);
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context->VSSetConstantBuffers(0, 3, cbs);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(nullptr, nullptr, 0);
        for (int i = 0; i < 12; ++i)
            context->DrawInstanced(9, 2, 0, 0);
        // each eye's HZB
        context->OMSetRenderTargets(0, nullptr, nullptr);
        for (int e = 0; e < 2; ++e) {
            const float x = e == 0 ? 0.0f : w + gap;
            const float hp[8] = {w, h, x, 0, x / bw, (x + w) / bw, 0, 0};
            write(hzbParams.Get(), hp, sizeof(hp));
            ID3D11Buffer* hc = hzbParams.Get();
            context->CSSetConstantBuffers(0, 1, &hc);
            ID3D11ShaderResourceView* din = depthSrv.Get();
            context->CSSetShaderResources(0, 1, &din);
            ID3D11UnorderedAccessView* out = hzbUav[e].Get();
            context->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
            context->CSSetShader(hzbCs.Get(), nullptr, 0);
            context->Dispatch(static_cast<UINT>(w / 2 + 7) / 8, static_cast<UINT>(h / 2 + 7) / 8, 1);
            ID3D11UnorderedAccessView* noU = nullptr;
            ID3D11ShaderResourceView* noS = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &noU, nullptr);
            context->CSSetShaderResources(0, 1, &noS);
        }
        // the base pass
        for (auto& r : gbRtv)
            context->ClearRenderTargetView(r.Get(), black);
        ID3D11RenderTargetView* gbuf[3] = {gbRtv[0].Get(), gbRtv[1].Get(), gbRtv[2].Get()};
        context->OMSetRenderTargets(3, gbuf, dsv.Get());
        context->OMSetDepthStencilState(depthEqual.Get(), 0);
        context->PSSetConstantBuffers(0, 3, cbs);
        context->PSSetShader(psBase.Get(), nullptr, 0);
        for (int i = 0; i < 12; ++i)
            context->DrawInstanced(9, 2, 0, 0);
        // velocity
        if (!noVelocity) {
            context->ClearRenderTargetView(velRtv.Get(), black);
            ID3D11RenderTargetView* v = velRtv.Get();
            context->OMSetRenderTargets(1, &v, dsv.Get());
            context->PSSetShader(psVelocity.Get(), nullptr, 0);
            for (int i = 0; i < 6; ++i)
                context->DrawInstanced(9, 2, 0, 0);
        }
        // per eye: the shadow mask, the sun light reading it, AO, reflections
        context->ClearRenderTargetView(maskRtv.Get(), black);
        context->ClearRenderTargetView(aoRtv.Get(), black);
        context->ClearRenderTargetView(traceRtv.Get(), black);
        context->ClearRenderTargetView(tallRtv.Get(), black);
        for (int e = 0; e < 2; ++e) {
            const float x = e == 0 ? 0.0f : w + gap;
            const float rect8[8] = {w, h, 0, 0, 1 / w, 1 / h, 0, 0};
            write(rectParams.Get(), rect8, sizeof(rect8));
            const D3D11_VIEWPORT evp = {x, 0, w, h, 0, 1};
            const D3D11_RECT esc = {static_cast<LONG>(x), 0, static_cast<LONG>(x + w), static_cast<LONG>(h)};
            context->RSSetViewports(1, &evp);
            context->RSSetScissorRects(1, &esc);
            ID3D11Buffer* rectCbs[3] = {rectParams.Get(), e == 0 ? view.Get() : instanced.Get(), pad.Get()};
            context->VSSetConstantBuffers(0, 3, rectCbs);
            context->PSSetConstantBuffers(0, 3, rectCbs);
            context->VSSetShader(rectVs.Get(), nullptr, 0);
            context->OMSetDepthStencilState(depthOff.Get(), 0);
            if (!noMask) {
                ID3D11RenderTargetView* mt = maskRtv.Get();
                context->OMSetRenderTargets(1, &mt, dsvRead.Get());
                context->PSSetShader(psMask.Get(), nullptr, 0);
                context->Draw(3, 0);
            }
            {  // the sun light: scene colour, on the eye depth (read-only), reading the depth and the mask
                ID3D11RenderTargetView* scene = gbRtv[0].Get();
                context->OMSetRenderTargets(1, &scene, dsvRead.Get());
                ID3D11ShaderResourceView* in[9] = {nullptr, nullptr, depthSrv.Get(), nullptr, nullptr, nullptr, nullptr, nullptr,
                                                   maskSrv.Get()};
                context->PSSetShaderResources(0, 9, in);
                context->PSSetShader(psSun.Get(), nullptr, 0);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* none[9] = {};
                context->PSSetShaderResources(0, 9, none);
            }
            if (!noAo) {
                ID3D11RenderTargetView* ao = aoRtv.Get();
                context->OMSetRenderTargets(1, &ao, nullptr);
                ID3D11ShaderResourceView* in[3] = {nullptr, nullptr, hzbSrv[e].Get()};
                context->PSSetShaderResources(0, 3, in);
                context->PSSetShader(psAo.Get(), nullptr, 0);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* none[3] = {};
                context->PSSetShaderResources(0, 3, none);
            }
            if (!noTrace) {
                ID3D11RenderTargetView* tr = traceRtv.Get();
                context->OMSetRenderTargets(1, &tr, nullptr);
                ID3D11ShaderResourceView* in[3] = {nullptr, tallSrv.Get(), hzbSrv[e].Get()};
                context->PSSetShaderResources(0, 3, in);
                context->PSSetShader(psTrace.Get(), nullptr, 0);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* none[3] = {};
                context->PSSetShaderResources(0, 3, none);
            }
        }
        // translucency, the output pass
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context->VSSetConstantBuffers(0, 3, cbs);
        context->PSSetConstantBuffers(0, 3, cbs);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(psOne.Get(), nullptr, 0);
        context->OMSetDepthStencilState(depthEqual.Get(), 0);
        ID3D11RenderTargetView* translucent = gbRtv[2].Get();
        context->OMSetRenderTargets(1, &translucent, dsv.Get());
        for (int i = 0; i < 4; ++i)
            context->DrawInstanced(9, 2, 0, 0);
        context->OMSetDepthStencilState(depthOff.Get(), 0);
        ID3D11RenderTargetView* out = outRtv.Get();
        context->OMSetRenderTargets(1, &out, nullptr);
        const D3D11_VIEWPORT ovp = {0, 0, 64, static_cast<float>(std::max(128u, BH + 30)), 0, 1};
        context->RSSetViewports(1, &ovp);
        context->Draw(3, 0);
        // each eye's tone mapping at its size (ACC without DLSS): one target per eye, a 3D LUT
        if (fsrRatios)  // (UE's transient targets: nothing left of an earlier frame outside what this one draws)
            for (int e = 0; e < 2; ++e)
                if (toneRtv[e]) {
                    const float marker[4] = {1, 0, 1, 1};  // (magenta: what no eye handed over may hold)
                    context->ClearRenderTargetView(toneRtv[e].Get(), marker);
                }
        for (int e = 0; e < 2; ++e) {
            const float x = e == 0 ? 0.0f : w + gap;
            // (uvrect: UE's UVViewportMin, UVViewportMax of the eye: X1/BW, 0, (X1 + W)/BW, H/BH)
            const float tc[8] = {(w - 0.5f) / bw, (h - 0.5f) / bh, (w - 0.5f) / bw, (h - 0.5f) / bh,
                                 x / bw, 0, (x + w) / bw, h / bh};
            write(toneParams.Get(), tc, sizeof(tc));
            const float r[12] = {w, h, 0, 0, w, h, x, 0, 1 / w, 1 / h, 1 / bw, 1 / bh};
            write(postRect.Get(), r, sizeof(r));
            ID3D11Buffer* postCbs[2] = {toneParams.Get(), postRect.Get()};
            context->VSSetConstantBuffers(0, 2, postCbs);
            context->PSSetConstantBuffers(0, 2, postCbs);
            ID3D11RenderTargetView* t = toneRtv[e].Get();
            context->OMSetRenderTargets(1, &t, nullptr);
            const float tx = noGapFinal && e == 1 ? w : x;  // (the no-gap final image: the right eye at x = W)
            const D3D11_VIEWPORT tvp = {tx, 0, w, h, 0, 1};
            const D3D11_RECT tsc = {static_cast<LONG>(tx), 0, static_cast<LONG>(tx + w), static_cast<LONG>(h)};
            context->RSSetViewports(1, &tvp);
            context->RSSetScissorRects(1, &tsc);
            ID3D11ShaderResourceView* in[3] = {gbSrv[0].Get(), gbSrv[0].Get(), lutSrv.Get()};
            context->PSSetShaderResources(0, 3, in);
            context->VSSetShader(postVs.Get(), nullptr, 0);
            context->PSSetShader(uvRect ? psToneUv.Get() : psTone.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[3] = {};
            context->PSSetShaderResources(0, 3, none);
        }
        if (fsrRatio > 0) {
            context->OMSetRenderTargets(0, nullptr, nullptr);  // (the right eye's tone target as an input now)
            for (int e = 0; e < 2; ++e) {  // EASU: the eye's rectangle at render size onto the offered size
                const float x = e == 0 ? 0.0f : w + gap;
                const float ep[12] = {x, 0, w, h, 1 / bw, 1 / bh, 0, 0, e == 0 ? 0.0f : offerW, 0, offerW, offerH};
                // (fsrRatios: FsrEasuConOffset's con0, con1 in their place)
                const float epr[12] = {w / offerW, h / offerH, 0.5f * w / offerW - 0.5f + x, 0.5f * h / offerH - 0.5f,
                                       1 / bw, 1 / bh, 1 / bw, -1 / bh, e == 0 ? 0.0f : offerW, 0, offerW, offerH};
                write(easuParams.Get(), fsrRatios ? epr : ep, sizeof(ep));
                ID3D11Buffer* easuCbs[2] = {easuParams.Get(), e == 0 ? view.Get() : instanced.Get()};  // (ACC binds the View)
                context->CSSetConstantBuffers(0, 2, easuCbs);
                ID3D11ShaderResourceView* in = toneSrv[e].Get();
                context->CSSetShaderResources(0, 1, &in);
                context->CSSetSamplers(0, 1, sampler.GetAddressOf());
                ID3D11UnorderedAccessView* ou = upUav[e].Get();
                context->CSSetUnorderedAccessViews(0, 1, &ou, nullptr);
                context->CSSetShader(fsrRatios ? easuRatioCs.Get() : easuCs.Get(), nullptr, 0);
                context->Dispatch((OW + 7) / 8, (OH + 7) / 8, 1);
                ID3D11UnorderedAccessView* noU = nullptr;
                ID3D11ShaderResourceView* noS = nullptr;
                context->CSSetUnorderedAccessViews(0, 1, &noU, nullptr);
                context->CSSetShaderResources(0, 1, &noS);
            }
            for (int e = 0; e < 2; ++e) {  // RCAS: into the final image, the right eye at x = O
                const float cw = e == 0 ? offerW : 2 * offerW;
                const float r[12] = {offerW, offerH, 0, 0, offerW, offerH, e == 0 ? 0.0f : offerW, 0, 1 / offerW, 1 / offerH, 1 / cw, 1 / offerH};
                write(postRect.Get(), r, sizeof(r));
                ID3D11Buffer* postCbs[2] = {toneParams.Get(), postRect.Get()};
                context->VSSetConstantBuffers(0, 2, postCbs);
                context->PSSetConstantBuffers(0, 2, postCbs);
                ID3D11RenderTargetView* t = finalRtv.Get();
                context->OMSetRenderTargets(1, &t, nullptr);
                const D3D11_VIEWPORT fvp = {e == 0 ? 0.0f : offerW, 0, offerW, offerH, 0, 1};
                const D3D11_RECT fsc = {static_cast<LONG>(fvp.TopLeftX), 0, static_cast<LONG>(fvp.TopLeftX + offerW), static_cast<LONG>(offerH)};
                context->RSSetViewports(1, &fvp);
                context->RSSetScissorRects(1, &fsc);
                ID3D11ShaderResourceView* in = upSrv[e].Get();
                context->PSSetShaderResources(0, 1, &in);
                context->VSSetShader(postVs.Get(), nullptr, 0);
                context->PSSetShader(psRcas.Get(), nullptr, 0);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* none = nullptr;
                context->PSSetShaderResources(0, 1, &none);
            }
        }
        // xrEndFrame
        ID3D11Texture2D* const eyeImages[2] = {fsrRatio > 0 ? finalTex.Get() : eyes8 ? eyeImage8[0].Get() : toneTex[0].Get(),
                                               fsrRatio > 0 ? finalTex.Get() : eyes8 ? eyeImage8[1].Get() : toneTex[1].Get()};
        const float ew = fsrRatio > 0 ? offerW : w, eh = fsrRatio > 0 ? offerH : h;  // (FSR: the eyes submitted at the offered size)
        const XrRect2Di rects[2] = {{{0, 0}, {static_cast<int32_t>(ew), static_cast<int32_t>(eh)}},
                                    {{static_cast<int32_t>(fsrRatio > 0 || noGapFinal ? ew : w + gap), 0},
                                     {static_cast<int32_t>(ew), static_cast<int32_t>(eh)}}};
        float uv[4][4] = {};
        if (ID3D11Texture2D* a = acc::api_focus_atlas(eyeImages, rects, uv)) {
            lastAtlas = a;
            std::memcpy(lastUv, uv, sizeof(uv));
        }
        acc::api_focus_frame_end();
    }
    // The atlas's left focus cell, read back at its centre (tone-10bit-eyes8: drawn in from the 10-bit image, its
    // alpha 1 and some colour; a copy refused or a draw that wrote nothing leaves it 0)
    if (fsrRatio > 0) {  // FSR's stages, read back: each upscaled eye and the final image's halves
        const auto mean_of = [&](ID3D11Texture2D* t, UINT x0, UINT x1, UINT y1) {
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.MiscFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> st;
            double sum = 0, n = 0;
            if (SUCCEEDED(device->CreateTexture2D(&d, nullptr, &st))) {
                context->CopyResource(st.Get(), t);
                D3D11_MAPPED_SUBRESOURCE mm{};
                if (SUCCEEDED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &mm))) {
                    for (UINT y = 0; y < y1 && y < d.Height; ++y)
                        for (UINT x = x0; x < x1 && x < d.Width; ++x) {
                            const uint8_t* px = static_cast<const uint8_t*>(mm.pData) + y * mm.RowPitch + x * 4;
                            sum += px[0] + px[1] + px[2];
                            ++n;
                        }
                    context->Unmap(st.Get(), 0);
                }
            }
            return n ? sum / n : -1.0;
        };
        std::printf("FSRSTAGES tone eye0 %.1f eye1 %.1f; upscaled eye0 %.1f eye1 %.1f; final eye0 %.1f eye1 %.1f\n",
                    mean_of(toneTex[0].Get(), 0, static_cast<UINT>(w), static_cast<UINT>(h)),
                    mean_of(toneTex[1].Get(), static_cast<UINT>(w + gap), static_cast<UINT>(2 * w + gap), static_cast<UINT>(h)),
                    mean_of(upTex[0].Get(), 0, OW, OH), mean_of(upTex[1].Get(), OW, 2 * OW, OH),
                    mean_of(finalTex.Get(), 0, OW, OH), mean_of(finalTex.Get(), OW, 2 * OW, OH));
    }
    if (lastAtlas) {  // (phase 8, S2b: every variant's four views measured; a black focus view fails it)
        D3D11_TEXTURE2D_DESC ad{};
        lastAtlas->GetDesc(&ad);
        ad.Usage = D3D11_USAGE_STAGING;
        ad.BindFlags = 0;
        ad.MiscFlags = 0;
        ad.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        const DXGI_FORMAT fmt = ad.Format;
        ad.Format = fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM : fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : fmt;
        ComPtr<ID3D11Texture2D> staging;
        if (SUCCEEDED(device->CreateTexture2D(&ad, nullptr, &staging))) {
            context->CopyResource(staging.Get(), lastAtlas);
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                double mean[4] = {};
                for (int v = 0; v < 4; ++v) {
                    const UINT x0 = static_cast<UINT>(lastUv[v][0] * ad.Width), y0 = static_cast<UINT>(lastUv[v][1] * ad.Height);
                    const UINT x1 = static_cast<UINT>((lastUv[v][0] + lastUv[v][2]) * ad.Width), y1 = static_cast<UINT>((lastUv[v][1] + lastUv[v][3]) * ad.Height);
                    double sum = 0, n = 0;
                    for (UINT y = y0; y < y1 && y < ad.Height; ++y)
                        for (UINT x = x0; x < x1 && x < ad.Width; ++x) {
                            const uint8_t* px = static_cast<const uint8_t*>(map.pData) + y * map.RowPitch + x * 4;
                            sum += px[0] + px[1] + px[2];
                            ++n;
                        }
                    mean[v] = n ? sum / n : -1;
                }
                std::printf("ATLASVIEWS left eye %.1f, right eye %.1f, left focus %.1f, right focus %.1f\n", mean[0], mean[1], mean[2], mean[3]);
                // the views bit for bit (the diagnostics-off run must give the same), and the marker colour in the eyes
                for (int v = 0; v < 4; ++v) {
                    const UINT x0 = static_cast<UINT>(lastUv[v][0] * ad.Width), y0 = static_cast<UINT>(lastUv[v][1] * ad.Height);
                    const UINT x1 = static_cast<UINT>((lastUv[v][0] + lastUv[v][2]) * ad.Width), y1 = static_cast<UINT>((lastUv[v][1] + lastUv[v][3]) * ad.Height);
                    uint64_t hash = 1469598103934665603ull;
                    unsigned marker = 0;
                    for (UINT y = y0; y < y1 && y < ad.Height; ++y)
                        for (UINT x = x0; x < x1 && x < ad.Width; ++x) {
                            const uint8_t* px = static_cast<const uint8_t*>(map.pData) + y * map.RowPitch + x * 4;
                            for (int c = 0; c < 4; ++c)
                                hash = (hash ^ px[c]) * 1099511628211ull;
                            marker += px[0] > 200 && px[1] < 40 && px[2] > 200 ? 1 : 0;
                        }
                    std::printf("ATLASHASH%d %016llx\n", v, static_cast<unsigned long long>(hash));
                    if (v < 2)
                        std::printf("ATLASMARKER%d %u\n", v, marker);
                }
                // each eye's cell on a 16 x 12 grid of its centres (the same picture whatever its size)
                for (int v = 0; v < 2; ++v) {
                    std::printf("ATLASGRID%d", v);
                    for (int gy = 0; gy < 12; ++gy)
                        for (int gx = 0; gx < 16; ++gx) {
                            const UINT x = static_cast<UINT>((lastUv[v][0] + lastUv[v][2] * (gx + 0.5) / 16) * ad.Width);
                            const UINT y = static_cast<UINT>((lastUv[v][1] + lastUv[v][3] * (gy + 0.5) / 12) * ad.Height);
                            const uint8_t* px = static_cast<const uint8_t*>(map.pData) + y * map.RowPitch + x * 4;
                            std::printf(" %d", px[0] + px[1] + px[2]);
                        }
                    std::printf("\n");
                }
                context->Unmap(staging.Get(), 0);
            }
        }
    }
    if (lastAtlas && eyes8) {
        D3D11_TEXTURE2D_DESC ad{};
        lastAtlas->GetDesc(&ad);
        const UINT cx = static_cast<UINT>((lastUv[2][0] + lastUv[2][2] / 2) * ad.Width),
                   cy = static_cast<UINT>((lastUv[2][1] + lastUv[2][3] / 2) * ad.Height);
        D3D11_TEXTURE2D_DESC sd = ad;
        sd.Width = sd.Height = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        const D3D11_BOX one = {cx, cy, 0, cx + 1, cy + 1, 1};
        if (SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &staging))) {
            context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, lastAtlas, 0, &one);
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                const uint8_t* px = static_cast<const uint8_t*>(map.pData);
                std::printf("ATLASPIX format %d at %u,%u: %u %u %u %u\n", static_cast<int>(ad.Format), cx, cy, px[0], px[1],
                            px[2], px[3]);
                context->Unmap(staging.Get(), 0);
            }
        }
    }
    if (infoQueue) {  // (S2a) every error and corruption message of the run
        unsigned errors = 0, warnings = 0;
        const UINT64 n = infoQueue->GetNumStoredMessages();
        for (UINT64 k = 0; k < n; ++k) {
            SIZE_T len = 0;
            infoQueue->GetMessage(k, nullptr, &len);
            std::vector<char> buf(len);
            D3D11_MESSAGE* msg = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
            if (FAILED(infoQueue->GetMessage(k, msg, &len)))
                continue;
            if (msg->Severity <= D3D11_MESSAGE_SEVERITY_ERROR) {
                if (errors++ < 20)
                    std::printf("D3DMSG %s %d %.*s\n", msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : "ERROR",
                                static_cast<int>(msg->ID), static_cast<int>(msg->DescriptionByteLength), msg->pDescription);
            } else if (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING) {
                if (warnings++ < 10)
                    std::printf("D3DWARN %d %.*s\n", static_cast<int>(msg->ID), static_cast<int>(msg->DescriptionByteLength),
                                msg->pDescription);
            }
        }
        std::printf("D3DERRORS %u warnings %u of %llu messages\n", errors, warnings, static_cast<unsigned long long>(n));
    }
    const std::vector<acc::settings_trace::Field> ledger = acc::focus_trace::latest_ledger();
    const std::wstring recordPath = acc::focus_trace::last_record_path();
    acc::api_focus_stop();
    acc::focus_trace::on = false;

    std::printf("VARIANT %s fixes %s\n", name.c_str(), fixesOff ? "off" : "on");
    {
        const acc::ApiFocusTotals t = acc::api_focus_totals();
        std::printf("MVR way %d, %llu draws with their focus views, %llu without a twin; room %.2f (eyes %gx%g, periphery "
                    "%gx%g, focus %gx%g); ledger room=%s cut=%s focus=%s mvr=%s; eye-layout colour textures made %llu, twins "
                    "%llu, an eye's second tone pass %llu\n",
                    acc::api_focus_multi_view_way(), t.mvrFocusDraws, t.mvrNoTwinDraws, roomFactor, w, h, peripheryW, peripheryH,
                    focusW, focusH, field(ledger, "room").c_str(), field(ledger, "cut").c_str(), field(ledger, "focus").c_str(),
                    field(ledger, "mvr").c_str(), t.virtualColourMade, t.twinTextures, t.toneSecondClaims);
    }
    std::string claimed, missed;
    for (const auto& [step, ok] : ledger_steps(ledger))
        (ok ? claimed : missed) += (ok ? (claimed.empty() ? "" : ", ") : (missed.empty() ? "" : ", ")) + step;
    std::printf("CLAIMED %s\n", claimed.empty() ? "none" : claimed.c_str());
    std::printf("MISSED %s\n", missed.empty() ? "none" : missed.c_str());
    std::string ledgerLine;
    for (const auto& f : ledger)
        ledgerLine += " " + f.name + "=" + f.value;
    std::printf("LEDGER%s\n", ledgerLine.c_str());
    int nearMisses = 0;
    for (const std::string& l : acc::settings_trace::recent_lines()) {
        if (l.find("unclaimed pass") != std::string::npos && nearMisses++ < 40)
            std::printf("NEARMISS %s\n", l.c_str());
        else if (l.find("acc pipeline: frame") != std::string::npos || l.find("acc pipeline: was, now") != std::string::npos ||
                 l.find("acc settings: snapshot") != std::string::npos || l.find("acc pipeline: capture") != std::string::npos ||
                 l.find("acc pipeline: tick") != std::string::npos || l.find("acc pipeline: refusals") != std::string::npos ||
                 l.find("acc pipeline: tone claims") != std::string::npos)
            std::printf("LOG %s\n", l.c_str());
    }
    // the variant's own pass record, replayed
    acc_replay::Record rec;
    std::string recPath;
    for (const wchar_t ch : recordPath)
        recPath += ch < 128 ? static_cast<char>(ch) : '?';
    {
        std::error_code sizeEc;
        const auto bytes = recordPath.empty() ? 0 : std::filesystem::file_size(recordPath, sizeEc);
        std::printf("RECORD %llu bytes\n", sizeEc ? 0ull : static_cast<unsigned long long>(bytes));
    }
    if (!recordPath.empty() && acc_replay::read_record(recPath, rec)) {
        const acc_replay::Result r = acc_replay::replay(rec);
        std::string rc;
        for (const std::string& s : acc_replay::steps())
            if (r.claimed.count(s))
                rc += (rc.empty() ? "" : ", ") + s;
        std::printf("REPLAY %zu passes; steps claimed by the replay: %s; roles agree %d of %d\n", rec.passes.size(),
                    rc.empty() ? "none" : rc.c_str(), r.agree, r.compared);
        for (const std::string& d : r.disagreements)
            std::printf("REPLAYROLE %s\n", d.c_str());
        std::printf("AGREE %d %d\n", r.agree, r.compared);
        std::filesystem::remove(recordPath, ec);
    } else {
        std::printf("REPLAY no pass record\n");
        std::printf("AGREE 0 -1\n");
    }
    std::filesystem::remove_all(dir, ec);
    return 0;
}

// ---- the parent: each variant in a process of its own --------------------------------------------------------------
struct ChildRun {
    int exit = -1;
    std::string out;
};
// The environment block for one child: the parent's, with TEMP, TMP and SIM_QVFR_LOG in a folder of the child's own, so
// children running side by side never share a settings folder or a log.
std::vector<wchar_t> child_environment(const std::wstring& folder) {
    std::vector<wchar_t> block;
    const auto add = [&block](const std::wstring& entry) { block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1); };
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* e = env; *e; e += std::wcslen(e) + 1) {
            const std::wstring entry(e);
            if (_wcsnicmp(e, L"TEMP=", 5) != 0 && _wcsnicmp(e, L"TMP=", 4) != 0 && _wcsnicmp(e, L"SIM_QVFR_LOG=", 13) != 0)
                add(entry);
        }
        FreeEnvironmentStringsW(env);
    }
    add(L"TEMP=" + folder);
    add(L"TMP=" + folder);
    add(L"SIM_QVFR_LOG=" + folder + L"\\test.log");
    block.push_back(0);
    return block;
}

ChildRun run_child(const char* variant, bool fixesOff) {
    ChildRun r;
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string cmd = std::string("\"") + exe + "\" acc_settings_variants_test " + variant + (fixesOff ? " off" : "");
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::string leaf = std::string("child-") + variant + (fixesOff ? "-off" : "");
    const std::filesystem::path folder = std::filesystem::path(tmp) / std::wstring(leaf.begin(), leaf.end());
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    std::vector<wchar_t> environment = child_environment(folder.wstring());
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0))
        return r;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi = {};
    std::vector<char> line(cmd.begin(), cmd.end());
    line.push_back(0);
    if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT, environment.data(), nullptr,
                        &si, &pi)) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        return r;
    }
    CloseHandle(writePipe);
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(readPipe, buf, sizeof(buf), &n, nullptr) && n > 0)
        r.out.append(buf, n);
    CloseHandle(readPipe);
    if (WaitForSingleObject(pi.hProcess, 120000) != WAIT_OBJECT_0)
        TerminateProcess(pi.hProcess, 99);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    r.exit = static_cast<int>(code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    std::filesystem::remove_all(folder, ec);
    return r;
}

std::vector<std::string> lines_with(const std::string& text, const char* prefix) {
    std::vector<std::string> out;
    size_t at = 0;
    const size_t n = std::strlen(prefix);
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        std::string l = text.substr(at, end - at);
        if (!l.empty() && l.back() == '\r')
            l.pop_back();
        if (l.compare(0, n, prefix) == 0)
            out.push_back(l.substr(n));
        at = end + 1;
    }
    return out;
}

// Every child run the checks below read, started side by side before them, a few at a time (each is a WARP device that
// runs several threads itself): the test then takes about as long as its slowest few children, not all of them in a row.
std::map<std::string, ChildRun> prefetched;
std::string run_key(const std::string& variant, bool off) { return variant + (off ? "|off" : "|on"); }
void prefetch_children() {
    std::vector<std::pair<std::string, bool>> jobs;
    for (const Variant& v : kVariants) {
        jobs.emplace_back(v.name, false);
        if (fixed_of(v.name))
            jobs.emplace_back(v.name, true);
        if (std::strncmp(v.name, "room-", 5) == 0)
            jobs.emplace_back(std::string(v.name) + "-noroom", false);
    }
    jobs.emplace_back("room-fsr-ratios-nodiag", false);
    std::vector<ChildRun> results(jobs.size());
    std::atomic<size_t> next{0};
    const unsigned width = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 6u);
    std::printf("     %zu child runs, %u side by side\n", jobs.size(), width);
    std::vector<std::thread> workers;
    for (unsigned w = 0; w < width; ++w)
        workers.emplace_back([&] {
            for (size_t i = next++; i < jobs.size(); i = next++)
                results[i] = run_child(jobs[i].first.c_str(), jobs[i].second);
        });
    for (std::thread& t : workers)
        t.join();
    for (size_t i = 0; i < jobs.size(); ++i)
        prefetched[run_key(jobs[i].first, jobs[i].second)] = std::move(results[i]);
}
ChildRun child(const std::string& variant, bool off) {
    const auto found = prefetched.find(run_key(variant, off));
    return found != prefetched.end() ? found->second : run_child(variant.c_str(), off);
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc > 1)
        return run_variant(argv[1], argc > 2 && std::strcmp(argv[2], "off") == 0);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // The planar mirror at ACC's own sizes (eye targets 6928x2784, its View's BufferSize the eye pair's, drawn into the
    // eye depth): the View test alone, beside the rig's scaled run.
    for (const float mw : {1024.0f, 2048.0f, 4096.0f}) {
        const pc::ViewVerdict v = pc::eye_view({6928, 2784, mw, mw / 4, 6928, 2784, 6928, 2784, false}, true);
        std::printf("     the View test at ACC's sizes, a mirror %gx%g with the eye pair's BufferSize: %s (%d tests failed; "
                    "first: %s, wanted %s got %s)\n", mw, mw / 4,
                    v.kind == pc::ViewKind::kEye ? "TAKEN FOR AN EYE" : v.kind == pc::ViewKind::kAdopt ? "ADOPTED AS THE EYE PAIR" : "not an eye",
                    v.v.failed, v.v.refusal.test, v.v.refusal.wanted.c_str(), v.v.refusal.got.c_str());
    }
    prefetch_children();
    std::printf("\n| variant | fixes | steps claimed | steps missed | replayed roles agree |\n|---|---|---|---|---|\n");
    std::string details;
    double mirrorFix[3] = {-1, 0, 0}, mirrorNoFix[3] = {-1, 0, 0};  // focus mean, prepass, base (the last frame)
    for (const Variant& v : kVariants) {
        const Fixed* fx = fixed_of(v.name);
        for (const bool off : {false, true}) {
            if (off && !fx)
                continue;
            const std::string tag = std::string(v.name) + (fx ? (off ? " (fixes off)" : " (fixes on)") : "");
            const ChildRun r = child(v.name, off);
            const std::vector<std::string> claimed = lines_with(r.out, "CLAIMED "), missed = lines_with(r.out, "MISSED "),
                                           agree = lines_with(r.out, "AGREE "), ledgerLine = lines_with(r.out, "LEDGER");
            int a = 0, c = -1;
            if (!agree.empty())
                sscanf_s(agree[0].c_str(), "%d %d", &a, &c);
            std::printf("| %s | %s | %s | %s | %s |\n", v.name, off ? "off" : "on", claimed.empty() ? "(no report)" : claimed[0].c_str(),
                        missed.empty() ? "(no report)" : missed[0].c_str(),
                        c < 0 ? "no record" : (std::to_string(a) + " of " + std::to_string(c)).c_str());
            details += "\n---- " + tag + ": " + v.what + " (exit " + std::to_string(r.exit) + ")\n";
            for (const char* p : {"LEDGER", "MVR ", "ATLASVIEWS ", "RESTART ", "RECORD ", "REPLAY ", "REPLAYROLE ", "ATLASPIX ", "LOG ", "NEARMISS ", "SETUP ", "FAIL "})
                for (const std::string& l : lines_with(r.out, p))
                    details += std::string(p) + l + "\n";
            const bool ran = r.exit == 0 && !claimed.empty();
            check(ran, tag + ": ran to its end without a crash (exit " + std::to_string(r.exit) + ")");
            {  // phase 8 (S2a): the debug layer's errors; (S2b) the focus views hold an image
                const std::vector<std::string> dl = lines_with(r.out, "DEBUGLAYER "), de = lines_with(r.out, "D3DERRORS ");
                for (const std::string& l : lines_with(r.out, "D3DMSG "))
                    std::printf("     D3DMSG %s: %s\n", tag.c_str(), l.c_str());
                for (const std::string& l : lines_with(r.out, "D3DWARN "))
                    std::printf("     D3DWARN %s: %s\n", tag.c_str(), l.c_str());
                if (!dl.empty() && dl[0] == "on")
                    check(!de.empty() && de[0].rfind("0 ", 0) == 0,
                          tag + ": no debug-layer error or corruption (" + (de.empty() ? std::string("no report") : de[0]) + ")");
                else if (std::strcmp(v.name, "baseline") == 0 && !off)
                    std::printf("     DEBUGLAYER %s\n", dl.empty() ? "no report" : dl[0].c_str());
                const std::vector<std::string> av = lines_with(r.out, "ATLASVIEWS ");
                double le2 = 0, re2 = 0, lf2 = -1, rf2 = -1;
                if (!av.empty())
                    sscanf_s(av[0].c_str(), "left eye %lf, right eye %lf, left focus %lf, right focus %lf", &le2, &re2, &lf2, &rf2);
                const bool breakRun = std::strstr(v.name, "-nofix") != nullptr || off;
                std::printf("     FOCUS %s: focus %.1f / %.1f, eyes %.1f / %.1f\n", tag.c_str(), lf2, rf2, le2, re2);
                if (ran && !breakRun)
                    check(lf2 > 20 && rf2 > 20, tag + ": both focus views hold an image (not black)");
            }
            const std::vector<std::string> restart = lines_with(r.out, "RESTART "), record = lines_with(r.out, "RECORD ");
            check(ran && !restart.empty() && restart[0] == "trace on 1, key kept 1",
                  tag + ": the trace on again in the game's second session (" + (restart.empty() ? std::string("no report") : restart[0]) + ")");
            unsigned long long recordBytes = 0;
            if (!record.empty())
                sscanf_s(record[0].c_str(), "%llu", &recordBytes);
            check(ran && recordBytes > 500, tag + ": the capture's pass record file written (" + std::to_string(recordBytes) + " bytes)");
            const std::string fixesField = std::string(" fixes=") + (off ? "off" : "on");
            check(ran && !ledgerLine.empty() && ledgerLine[0].find(fixesField) != std::string::npos,
                  tag + ": the ledger says" + fixesField);
            if (std::strcmp(v.name, "baseline") == 0 || (fx && !off)) {
                check(ran && !missed.empty() && missed[0] == "none", tag + ": every chain step claimed by its ledger");
                check(ran && c > 0 && a == c, tag + ": the roles the live code wrote agree with the replay of its pass record (" +
                                                  std::to_string(a) + " of " + std::to_string(c) + ")");
            } else if (fx && off) {
                for (const std::string& step : fx->missedOff)
                    check(ran && !missed.empty() && (", " + missed[0] + ",").find(", " + step + ",") != std::string::npos,
                          tag + ": still misses " + step + " (the fix is what takes it)");
            } else if (ran && !missed.empty() && missed[0] != "none") {
                std::printf("     expected suspect (reported, not failed): %s misses %s\n", v.name, missed[0].c_str());
            }
            if (std::strncmp(v.name, "room-", 5) == 0 && !off) {
                const std::vector<std::string> mvr = lines_with(r.out, "MVR ");
                unsigned long long draws = 0, noTwin = 0, colour = 0;
                int way = -1;
                const size_t at = mvr.empty() ? std::string::npos : mvr[0].find("colour textures made ");
                if (!mvr.empty())
                    sscanf_s(mvr[0].c_str(), "way %d, %llu draws with their focus views, %llu without a twin", &way, &draws, &noTwin);
                if (at != std::string::npos)
                    sscanf_s(mvr[0].c_str() + at, "colour textures made %llu", &colour);
                check(ran && draws > 0 && way == 2, tag + ": the focus views drawn through MVR (" +
                                                       (mvr.empty() ? std::string("no report") : mvr[0]) + ")");
                check(ran && !missed.empty() && missed[0] == "none", tag + ": every chain step claimed with the room");
                check(ran && colour <= 2, tag + ": no texture made again frame after frame (" + std::to_string(colour) + " eye-layout colour textures)");
                const std::vector<std::string> views = lines_with(r.out, "ATLASVIEWS ");
                double le = 0, re = 0, lf = 0, rf = 0;
                const bool read = !views.empty() && sscanf_s(views[0].c_str(), "left eye %lf, right eye %lf, left focus %lf, right focus %lf", &le, &re, &lf, &rf) == 4;
                // (a -nouv run's eyes may be black: the break it shows, accset4 launch 3; its focus views hold an image)
                const bool nouvRun = std::strstr(v.name, "-nouv") != nullptr;
                check(read && (nouvRun || (le > 20 && re > 20)) && lf > 20 && rf > 20,
                      tag + ": the atlas's four views hold an image (" + (views.empty() ? std::string("not read") : views[0]) + ")");
                // the eyes the same picture as without the room (the cut and FSR's upscale keep the eye whole): a 16 x 12
                // grid of each eye cell, against the variant run without the room
                const ChildRun ref = child(std::string(v.name) + "-noroom", false);
                bool nouvDiffers = false;
                for (int eye = 0; eye < 2; ++eye) {
                    const std::string key = "ATLASGRID" + std::to_string(eye);
                    const std::vector<std::string> ga = lines_with(r.out, key.c_str()), gb = lines_with(ref.out, key.c_str());
                    double diff = 0;
                    int n = 0, worst = 0;
                    if (!ga.empty() && !gb.empty()) {
                        std::istringstream sa(ga[0]), sb(gb[0]);
                        int va = 0, vb = 0;
                        while (sa >> va && sb >> vb) {
                            diff += std::abs(va - vb);
                            worst = std::max(worst, std::abs(va - vb));
                            ++n;
                        }
                    }
                    char t[200];
                    const bool nouv = std::strstr(v.name, "-nouv") != nullptr;
                    std::snprintf(t, sizeof(t), ": eye %d %s as without the room (%d points, mean difference %.1f, largest %d of 765)",
                                  eye, nouv ? "NOT the same picture (acc_cut_uv_rewrite off: the break)" : "the same picture", n,
                                  n ? diff / n : -1.0, worst);
                    std::printf("     GRID %s eye %d: mean difference %.1f, largest %d (%d points)\n", v.name, eye, n ? diff / n : -1.0,
                                worst, n);
                    if (!nouv)
                        check(n == 192 && diff / n < 12, tag + t);
                    else
                        nouvDiffers = nouvDiffers || (n == 192 && diff / n >= 12);
                }
                if (std::strstr(v.name, "-nouv"))
                    check(nouvDiffers, tag + ": without acc_cut_uv_rewrite an eye differs from the run without the room (the "
                                             "rig shows the break it fixes)");
            }
            // phase 7: FSR at accset5's room: no marker pixel in the eyes with the rewrite, some without it
            if (std::strstr(v.name, "-real") && !off) {
                const std::vector<std::string> m0 = lines_with(r.out, "ATLASMARKER0 "), m1 = lines_with(r.out, "ATLASMARKER1 ");
                const unsigned a0 = m0.empty() ? 99999u : static_cast<unsigned>(std::atoi(m0[0].c_str())),
                               a1 = m1.empty() ? 99999u : static_cast<unsigned>(std::atoi(m1[0].c_str()));
                std::printf("     MARKER %s: eye 0 %u, eye 1 %u marker pixels\n", v.name, a0, a1);
                if (std::strstr(v.name, "-nouv"))
                    check(!m0.empty() && !m1.empty() && a0 + a1 > 0, tag + ": without the rewrite the eyes hold the marker colour (outside the "
                                                                    "drawn eye: " + std::to_string(a0 + a1) + " pixels)");
                else
                    check(!m0.empty() && !m1.empty() && a0 == 0 && a1 == 0, tag + ": no pixel outside the drawn eye in the eyes handed over (" + std::to_string(a0) +
                                                  ", " + std::to_string(a1) + ")");
            }
            // phase 7 (P2): the same run with every diagnostic off gives the same picture bit for bit
            if (std::strcmp(v.name, "room-fsr-ratios") == 0 && !off) {
                const ChildRun quiet = child("room-fsr-ratios-nodiag", false);
                bool same = true;
                std::string hashes;
                for (int k = 0; k < 4; ++k) {
                    const std::string key = "ATLASHASH" + std::to_string(k) + " ";
                    const std::vector<std::string> ha = lines_with(r.out, key.c_str()), hb = lines_with(quiet.out, key.c_str());
                    same = same && !ha.empty() && !hb.empty() && ha[0] == hb[0];
                    hashes += (k ? ", " : "") + (ha.empty() ? std::string("?") : ha[0]) + "/" + (hb.empty() ? std::string("?") : hb[0]);
                }
                std::printf("     NODIAG view hashes with/without the diagnostics: %s\n", hashes.c_str());
                check(same, tag + ": the four views handed over bit for bit the same with every diagnostic off");
            }
            // phase 7 (F4): the mirror left in the pixel stage: the focus views keep their geometry with the fix, lose it
            // without (the last frame is a mirror frame)
            if (std::strncmp(v.name, "mirror-stale", 12) == 0 && !off) {
                const std::vector<std::string> views = lines_with(r.out, "ATLASVIEWS ");
                double le = 0, re = 0, lf = -1, rf = -1;
                if (!views.empty())
                    sscanf_s(views[0].c_str(), "left eye %lf, right eye %lf, left focus %lf, right focus %lf", &le, &re, &lf, &rf);
                const uint64_t pp = ledgerLine.empty() ? 0 : std::strtoull(ledgerLine[0].substr(ledgerLine[0].find(" prepass=") + 9).c_str(), nullptr, 10);
                const uint64_t bb = ledgerLine.empty() ? 0 : std::strtoull(ledgerLine[0].substr(ledgerLine[0].find(" base=") + 6).c_str(), nullptr, 10);
                std::printf("     MIRRORSTALE %s: focus %.1f/%.1f, eyes %.1f/%.1f, the last frame's prepass redraws %llu, base %llu\n",
                            v.name, lf, rf, le, re, static_cast<unsigned long long>(pp), static_cast<unsigned long long>(bb));
                if (std::strstr(v.name, "-nofix")) {
                    mirrorNoFix[0] = lf;
                    mirrorNoFix[1] = static_cast<double>(pp);
                    mirrorNoFix[2] = static_cast<double>(bb);
                } else {
                    mirrorFix[0] = lf;
                    mirrorFix[1] = static_cast<double>(pp);
                    mirrorFix[2] = static_cast<double>(bb);
                }
                if (mirrorFix[0] >= 0 && mirrorNoFix[0] >= 0) {
                    check(mirrorFix[1] >= mirrorFix[2], "mirror-stale: with acc_mirror_stale_view the mirror frame's prepass is redrawn (" +
                                                            std::to_string(mirrorFix[1]) + " of " + std::to_string(mirrorFix[2]) + ")");
                    const bool reproduced = mirrorNoFix[1] < mirrorNoFix[2] &&
                                            std::fabs(mirrorNoFix[0] - mirrorFix[0]) > 0.25 * std::max(mirrorFix[0], mirrorNoFix[0]);
                    std::printf("     MIRRORSTALE the skip %s in the rig (without the fix: prepass %.0f of base %.0f, focus %.1f; with it %.1f)\n",
                                reproduced ? "REPRODUCED" : "NOT reproduced", mirrorNoFix[1], mirrorNoFix[2], mirrorNoFix[0], mirrorFix[0]);
                    check(reproduced, "mirror-stale-nofix: without the fix the mirror frame's prepass isn't redrawn and the focus "
                                      "views change (the flicker)");
                }
            }
            if (std::strcmp(v.name, "tone-10bit-eyes8") == 0 && !off) {
                const std::vector<std::string> pix = lines_with(r.out, "ATLASPIX ");
                unsigned f = 0, x = 0, y = 0, p0 = 0, p1 = 0, p2 = 0, p3 = 0;
                const bool read = !pix.empty() &&
                                  sscanf_s(pix[0].c_str(), "format %u at %u,%u: %u %u %u %u", &f, &x, &y, &p0, &p1, &p2, &p3) == 7;
                check(read && f == DXGI_FORMAT_B8G8R8A8_TYPELESS && p3 == 255 && (p0 | p1 | p2) != 0,
                      tag + ": the atlas (the eyes' 8-bit format) holds the 10-bit focus image drawn in at its focus cell (" +
                          (pix.empty() ? std::string("not read") : pix[0]) + ")");
            }
        }
    }
    std::printf("%s", details.c_str());
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
