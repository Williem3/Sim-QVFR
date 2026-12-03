// ACC's pass recognisers as plain decisions (games/acc/api_focus.cpp): which of UE's passes a draw or dispatch is, from
// its shape alone (targets and their formats, sizes, inputs, counts), with no device and no game state. api_focus.cpp
// gathers the facts each one needs where it decides and asks here; tests/acc_settings_replay_test.cpp replays recorded
// frames (logs\captures\acc-passes-<frame>.txt, [experiment] acc_settings_trace=1) through the same functions.
//
// Each recogniser answers a Verdict: `coarse` the pass is a candidate at all (the shape every such pass has), `failed`
// how many of the recogniser's specific tests it then failed, and the first of them (`refusal`: which test, what it
// wanted, what it got). A candidate that failed exactly one test is a near miss: what a lowered graphics setting that
// changes one property of a pass (a format, an input left out) looks like (`acc pipeline: unclaimed pass`).
//
// A pass record line (pass_line / parse_pass_line): space-separated key=value, sub-fields split by ':' and ','.
//   pass i=<n> kind=<D|DI|DII|DIinst|CS> count=<vertices|x> inst=<instances|y> z=<z> vp=<x>,<y>,<w>,<h> eye=<-1|0|1>
//        level=<0-3> dlss=<0|1> rt<k>=<w>x<h>:<format>:<view format>:<mips>[:<flags>] dsv=<w>x<h>:<format>[:<flags>]|none
//        uav<k>=<w>x<h>[x<d>]:<format>:<mips>[:<flags>] srv<k>=<dim>:<w>x<h>[x<d>]:<format>:<mips>[:<flags>]
//        vscb<k>|pscb<k>|cscb<k>=<bytes>[:<flags>] ds=<depth on>,<writes>,<func> blend=<0|1> role=<role>|none
// Flags are joined by '+': eyedepth hzb mask dlss scene (a texture); view W H X1 BW BH rect (a constant buffer).
#pragma once

#include <dxgiformat.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace acc::pass_classify {

// ---- Formats ----------------------------------------------------------------------------------------------------
inline std::string format_name(int f) {
    const char* n = nullptr;
    switch (f) {
        case DXGI_FORMAT_UNKNOWN: n = "UNKNOWN"; break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: n = "R32G32B32A32_FLOAT"; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: n = "R16G16B16A16_TYPELESS"; break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: n = "R16G16B16A16_FLOAT"; break;
        case DXGI_FORMAT_R16G16B16A16_UNORM: n = "R16G16B16A16_UNORM"; break;
        case DXGI_FORMAT_R32G32_FLOAT: n = "R32G32_FLOAT"; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: n = "R10G10B10A2_TYPELESS"; break;
        case DXGI_FORMAT_R10G10B10A2_UNORM: n = "R10G10B10A2_UNORM"; break;
        case DXGI_FORMAT_R11G11B10_FLOAT: n = "R11G11B10_FLOAT"; break;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: n = "R8G8B8A8_TYPELESS"; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM: n = "R8G8B8A8_UNORM"; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: n = "R8G8B8A8_UNORM_SRGB"; break;
        case DXGI_FORMAT_R16G16_TYPELESS: n = "R16G16_TYPELESS"; break;
        case DXGI_FORMAT_R16G16_FLOAT: n = "R16G16_FLOAT"; break;
        case DXGI_FORMAT_R16G16_UNORM: n = "R16G16_UNORM"; break;
        case DXGI_FORMAT_R32_TYPELESS: n = "R32_TYPELESS"; break;
        case DXGI_FORMAT_D32_FLOAT: n = "D32_FLOAT"; break;
        case DXGI_FORMAT_R32_FLOAT: n = "R32_FLOAT"; break;
        case DXGI_FORMAT_R24G8_TYPELESS: n = "R24G8_TYPELESS"; break;
        case DXGI_FORMAT_D24_UNORM_S8_UINT: n = "D24_UNORM_S8_UINT"; break;
        case DXGI_FORMAT_R32G8X24_TYPELESS: n = "R32G8X24_TYPELESS"; break;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: n = "D32_FLOAT_S8X24_UINT"; break;
        case DXGI_FORMAT_R16_FLOAT: n = "R16_FLOAT"; break;
        case DXGI_FORMAT_R16_UNORM: n = "R16_UNORM"; break;
        case DXGI_FORMAT_R8_UNORM: n = "R8_UNORM"; break;
        case DXGI_FORMAT_R8G8_UNORM: n = "R8G8_UNORM"; break;
        case DXGI_FORMAT_B8G8R8A8_UNORM: n = "B8G8R8A8_UNORM"; break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: n = "B8G8R8A8_TYPELESS"; break;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: n = "B8G8R8A8_UNORM_SRGB"; break;
        case DXGI_FORMAT_BC1_UNORM: n = "BC1_UNORM"; break;
        case DXGI_FORMAT_BC3_UNORM: n = "BC3_UNORM"; break;
        case DXGI_FORMAT_BC5_UNORM: n = "BC5_UNORM"; break;
        case DXGI_FORMAT_BC7_UNORM: n = "BC7_UNORM"; break;
        default: break;
    }
    char t[48];
    std::snprintf(t, sizeof(t), "%s(%d)", n ? n : "format", f);
    return t;
}

// ACC's velocity target (UE 4.26's RG16 or RGBA16 UNORM with the depth in .zw).
inline bool is_velocity_format(int f) {
    return f == DXGI_FORMAT_R16G16_UNORM || f == DXGI_FORMAT_R16G16_TYPELESS || f == DXGI_FORMAT_R16G16B16A16_UNORM ||
           f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}
// The mask passes' 8-bit targets (UE's light attenuation).
inline bool is_mask_format(int f) {
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}
// The eye-size tone mapping pass's 8-bit targets (its typeless textures too).
inline bool is_tone_format(int f) {
    return is_mask_format(f) || f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}
// The final (tone) image's formats: the 8-bit ones, and with [experiment] acc_tone_any_final_format (`any10`) the 10-bit
// one too (R10G10B10A2 UNORM or typeless: a lower post-process setting's final target, variant tone-10bit).
inline bool is_final_format(int f, bool any10) {
    return is_tone_format(f) || (any10 && (f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R10G10B10A2_TYPELESS));
}
// The float colour formats scene colour comes in: 16-bit float (Epic) or R11G11B10 (a lower setting; variant
// scene-r11g11b10). With [experiment] acc_scene_colour_any_format scene colour is known by identity (the base pass's
// target 0 this frame) in either; the "a float target of its own" tests take both.
inline bool is_scene_float_format(int f) { return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT; }
inline bool is_depth_format(int f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM:
            return true;
        default:
            return false;
    }
}

// ---- Verdicts ---------------------------------------------------------------------------------------------------
struct Refusal {
    const char* test = "";
    std::string wanted, got;  // (filled only when the verdict explains)
};
struct Why {
    std::string wanted, got;
};
// The recognisers run on every draw: a refusal's words are made only when asked (`explain`: the trace is on, the replay).
struct Verdict {
    bool yes = false;      // recognised
    bool coarse = false;   // a candidate at all
    int failed = 0;        // specific tests failed (coarse true)
    bool explain = false;  // fill refusal.wanted / .got
    Refusal refusal;       // the first of them
    template <class Make>
    void fail(const char* test, Make make) {
        if (failed++ == 0) {
            refusal.test = test;
            if (explain) {
                Why w = make();
                refusal.wanted = std::move(w.wanted);
                refusal.got = std::move(w.got);
            }
        }
    }
    bool near_miss() const { return coarse && failed == 1; }
    void settle() { yes = coarse && failed == 0; }
};
inline std::string num(double v) {
    char t[32];
    std::snprintf(t, sizeof(t), "%g", v);
    return t;
}
inline std::string yesno(bool b) { return b ? "yes" : "no"; }

// ---- Two-eye draws (api_focus.cpp on_draw_call) ----------------------------------------------------------------
struct PairFacts {
    unsigned instances = 0;
    bool instancedEntry = false;  // DrawIndexedInstanced or DrawInstanced
    int rtCount = 0;              // render targets bound
    bool dsv = false;
    bool rt0 = false;
    int rt0Format = 0;            // its view's format
    bool base = true, after = true;  // config: the base pass, velocity and translucency drawn again
};
struct PairRoles {
    bool pair = false, prepass = false, base = false, velocity = false, translucent = false;
    Verdict velocityVerdict;  // a one-target two-eye draw on depth: the velocity pass by its format
};
inline bool is_pair(unsigned instances, bool instancedEntry) { return instances >= 2 && instances % 2 == 0 && instancedEntry; }
inline PairRoles pair_roles(const PairFacts& f, bool explain = false) {
    PairRoles r;
    r.pair = is_pair(f.instances, f.instancedEntry);
    Verdict& v = r.velocityVerdict;
    v.explain = explain;
    v.coarse = f.after && r.pair && f.dsv && f.rtCount == 1 && f.rt0;
    if (v.coarse && !is_velocity_format(f.rt0Format))
        v.fail("format", [&] { return Why{"R16G16 or R16G16B16A16 UNORM", format_name(f.rt0Format)}; });
    v.settle();
    r.velocity = v.yes;
    r.translucent = f.after && r.pair && f.dsv && f.rtCount >= 1 && f.rtCount <= 2 && !r.velocity;
    r.prepass = r.pair && f.rtCount == 0 && f.dsv;
    r.base = f.base && r.pair && f.rtCount >= 3 && f.dsv;
    return r;
}

// An eye View among a two-eye draw's constant buffers (on_draw_call's swap): a View whose BufferSize is the depth target
// the draw draws into, one of a side-by-side pair filling it (UE's 2 px gap). Not a planar reflection's View (rect 0,0
// of its own size with the eye pair's BufferSize) nor a shadow pass's (the eyes' Views over another depth target).
constexpr int kPairGap = 2;
struct ViewFacts {
    float bufferW = 0, bufferH = 0;      // the View's BufferSize
    float viewW = 0, viewH = 0;          // its ViewSize
    float depthW = 0, depthH = 0;        // the depth target the draw draws into
    float eyeBufferW = 0, eyeBufferH = 0;  // the eye pair's targets as known so far
    bool baseDraw = false;
};
enum class ViewKind { kEye, kAdopt, kOtherShape, kOtherPairSize };
struct ViewVerdict {
    ViewKind kind = ViewKind::kOtherShape;
    Verdict v;  // the shape tests (coarse: it is a View)
};
inline ViewVerdict eye_view(const ViewFacts& f, bool explain = false) {
    ViewVerdict r;
    Verdict& v = r.v;
    v.explain = explain;
    v.coarse = true;
    if (std::fabs(f.bufferW - f.depthW) > 0.5f)
        v.fail("BufferSize width = depth target's", [&] { return Why{num(f.depthW), num(f.bufferW)}; });
    if (std::fabs(f.bufferH - f.depthH) > 0.5f)
        v.fail("BufferSize height = depth target's", [&] { return Why{num(f.depthH), num(f.bufferH)}; });
    if (2 * f.viewW + kPairGap > f.bufferW + 4.5f)
        v.fail("two views and the gap fit the buffer", [&] { return Why{"<= " + num(f.bufferW + 4.5f), num(2 * f.viewW + kPairGap)}; });
    if (f.bufferW - (2 * f.viewW + kPairGap) > 4.5f && f.bufferW > 2048.5f)
        v.fail("two views and the gap fill the buffer (wider than 2048)", [&] { return Why{">= " + num(f.bufferW - 4.5f), num(2 * f.viewW + kPairGap)}; });
    if (f.bufferH - f.viewH > 8.5f)
        v.fail("the view's height fills the buffer", [&] { return Why{">= " + num(f.bufferH - 8.5f), num(f.viewH)}; });
    if (f.viewH > f.bufferH + 0.5f)
        v.fail("the view's height within the buffer", [&] { return Why{"<= " + num(f.bufferH + 0.5f), num(f.viewH)}; });
    v.settle();
    if (!v.yes) {
        r.kind = ViewKind::kOtherShape;
        return r;
    }
    const bool other = std::fabs(f.bufferW - f.eyeBufferW) > 0.5f || std::fabs(f.bufferH - f.eyeBufferH) > 0.5f;
    if (f.bufferW * f.bufferH > f.eyeBufferW * f.eyeBufferH + 0.5f || (other && f.baseDraw))
        r.kind = ViewKind::kAdopt;  // a larger pair, or another met in the base pass: the eye pair's targets again
    else if (other)
        r.kind = ViewKind::kOtherPairSize;  // a pair of another size (the half-size targets)
    else
        r.kind = ViewKind::kEye;
    return r;
}

// ---- Per-eye passes (api_focus.cpp reissue_eye_draw) -------------------------------------------------------------
// A mask pass: geometry on the eye depth into one 8-bit target of the eye pair's size (UE's shadow projection).
struct MaskFacts {
    bool enabled = true;  // config.maskEyeLayout
    bool dsv = false;
    int rtTop = 0;
    bool rt0 = false, half = false;
    int rt0Format = 0;
};
inline Verdict mask(const MaskFacts& f, bool explain = false) {
    Verdict v;
    v.explain = explain;
    v.coarse = f.enabled && f.dsv && f.rtTop == 1 && f.rt0 && !f.half;
    if (v.coarse && !is_mask_format(f.rt0Format))
        v.fail("8-bit format", [&] { return Why{"B8G8R8A8 or R8G8B8A8 UNORM", format_name(f.rt0Format)}; });
    v.settle();
    return v;
}

// A pass tracing through the eye's screen (UE's screen-space reflections): one 16-bit float target of its own (not scene
// colour), no depth, the eye's HZB among its inputs and a texture taller than the eye targets (ACC's previous output;
// the last not asked while traceNoTall).
struct TraceFacts {
    bool enabled = true;  // config.traceInEye
    int level = 0;
    bool dsv = false;
    int rtTop = 0;
    bool rt0 = false;
    int rt0Format = 0;
    bool targetIsSceneColour = false;  // its target's twin is this frame's focus scene colour
    bool hzbInput = false, tallInput = false;
    bool noTall = true;  // traceNoTall
    bool anyFormat = false;  // [experiment] acc_scene_colour_any_format: R11G11B10_FLOAT taken as well
};
inline bool trace_format(const TraceFacts& f) {
    return f.rt0Format == DXGI_FORMAT_R16G16B16A16_FLOAT || (f.anyFormat && is_scene_float_format(f.rt0Format));
}
// The target test alone (api_focus.cpp: whether to look at the inputs at all).
inline bool own_float_target(const TraceFacts& f) {
    return f.enabled && f.level == 0 && !f.dsv && f.rtTop == 1 && f.rt0 && trace_format(f) && !f.targetIsSceneColour;
}
inline Verdict traces(const TraceFacts& f, bool explain = false) {
    Verdict v;
    v.explain = explain;
    v.coarse = f.enabled && f.level == 0 && !f.dsv && f.rtTop == 1 && f.rt0;
    if (!v.coarse)
        return v;
    if (!trace_format(f))
        v.fail("format", [&] {
            return Why{f.anyFormat ? "R16G16B16A16_FLOAT or R11G11B10_FLOAT" : format_name(DXGI_FORMAT_R16G16B16A16_FLOAT),
                       format_name(f.rt0Format)};
        });
    if (f.targetIsSceneColour)
        v.fail("target not scene colour", [&] { return Why{"a target of its own", "scene colour"}; });
    if (!f.hzbInput)
        v.fail("HZB input", [&] { return Why{"the eye's HZB read", "no HZB"}; });
    if (!f.tallInput && !f.noTall)
        v.fail("taller input", [&] { return Why{"a texture taller than the eye targets", "none"}; });
    v.settle();
    return v;
}

// The screen-space AO pass: a full-screen draw into one 8-bit single-channel target, no depth, the eye's HZB read.
struct AmbientFacts {
    bool enabled = true;  // config.aoUpscale
    int level = 0;
    bool dsv = false;
    int rtTop = 0;
    bool rt0 = false;
    unsigned count = 0;
    int rt0Format = 0;
    bool hzbInput = false;
};
inline Verdict ambient(const AmbientFacts& f, bool explain = false) {
    Verdict v;
    v.explain = explain;
    v.coarse = f.enabled && f.level == 0 && !f.dsv && f.rtTop == 1 && f.rt0 && f.count <= 6;
    if (!v.coarse)
        return v;
    if (f.rt0Format != DXGI_FORMAT_R8_UNORM)
        v.fail("format", [&] { return Why{format_name(DXGI_FORMAT_R8_UNORM), format_name(f.rt0Format)}; });
    if (!f.hzbInput)
        v.fail("HZB input", [&] { return Why{"the eye's HZB read", "no HZB"}; });
    v.settle();
    return v;
}

// ACC's eye-size tone mapping pass (composed, no DLSS or periphery DLAA): the eye's rectangle, one 8-bit target, no
// depth, a 3D colour table among its inputs, and with ACC's DLSS running only after its evaluation.
struct ToneFacts {
    bool composed = false;
    int level = 0;
    bool dsv = false;
    int rtTop = 0;
    bool rt0 = false, rtTwin = false;
    int rt0Format = 0;
    bool lut3d = false;
    bool accDlssRunning = false, accDlssNow = false;
    bool anyFinal = false;  // [experiment] acc_tone_any_final_format: a 10-bit final target taken as well
    // [experiment] acc_tone_single_claim: the tone pass reads scene colour or a float colour (TAA's output), never
    // another 8-bit image: a pass that reads one is a later pass over the final image (ACC's FXAA drawn at the render
    // size before FSR's upscale, 2026-12-02 accset2 capture 26888 passes 1232/1265: two tone passes per eye a frame).
    bool singleClaim = false;
    bool input8bit = false;  // its first input (t0) an 8-bit texture, not this frame's scene colour
};
inline Verdict tone_like(const ToneFacts& f, bool explain = false) {
    Verdict v;
    v.explain = explain;
    v.coarse = f.composed && f.level == 0 && !f.dsv && f.rtTop == 1 && f.rt0 && f.rtTwin;
    if (!v.coarse)
        return v;
    if (!is_final_format(f.rt0Format, f.anyFinal))
        v.fail("8-bit format", [&] {
            return Why{f.anyFinal ? "B8G8R8A8, R8G8B8A8 or R10G10B10A2" : "B8G8R8A8 or R8G8B8A8", format_name(f.rt0Format)};
        });
    if (!f.lut3d)
        v.fail("3D LUT input", [&] { return Why{"a 3D colour table", "none"}; });
    if (f.accDlssRunning && !f.accDlssNow)
        v.fail("after ACC's DLSS", [&] { return Why{"ACC's DLSS evaluated this frame", "not yet"}; });
    if (f.singleClaim && f.input8bit)
        v.fail("scene colour input", [&] { return Why{"a float or 10-bit colour at t0", "an 8-bit image (a pass after the tone mapper)"}; });
    v.settle();
    return v;
}

// ACC's final image two eyes wide with no gap between them (2026-12-02 accset2: AA at TAA, 6186x2484 for eyes 3093 wide
// in 6192x2484 eye targets; FSR's output too): the right eye at x = the eye's width. [experiment] acc_tone_no_gap_target.
inline bool no_gap_pair(unsigned targetW, unsigned targetH, float eyeW, float eyeH) {
    return eyeW > 0.5f && eyeH > 0.5f && std::fabs(static_cast<float>(targetW) - 2 * eyeW) < 2.5f &&
           std::fabs(static_cast<float>(targetH) - eyeH) < 2.5f;
}
// The eye of a full-size eye viewport in a no-gap pair: 0 at x 0, 1 at x = the eye's width, else -1.
inline int no_gap_eye(float vpX, float vpY, float vpW, float vpH, float eyeW, float eyeH) {
    if (std::fabs(vpY) > 0.5f || std::fabs(vpW - eyeW) > 0.5f || std::fabs(vpH - eyeH) > 0.5f)
        return -1;
    return std::fabs(vpX) < 0.5f ? 0 : std::fabs(vpX - eyeW) < 0.5f ? 1 : -1;
}

// UE's DrawRectangle parameters of the eye-size tone pass (the eye's screen rule): W, H, 0, 0, W, H, X (the eye's place,
// 0, or the right eye's W), Y, 1/W, 1/H. `r` at least 12 floats.
inline bool eye_screen_rect(const float* r, float W, float H, float X, float Y, int e) {
    const auto is = [](float v, double want) { return std::fabs(v - want) <= 1e-5 * std::fabs(want); };
    return is(r[0], W) && is(r[1], H) && r[2] == 0 && r[3] == 0 && is(r[4], W) && is(r[5], H) &&
           (std::fabs(r[6] - X) < 3.5f || std::fabs(r[6]) < 0.5f || (e == 1 && std::fabs(r[6] - W) < 2.5f)) &&
           (std::fabs(r[7] - Y) < 0.5f || std::fabs(r[7]) < 0.5f) && is(r[8], 1.0 / W) && is(r[9], 1.0 / H);
}

// UE's deferred directional light: a 3-vertex full-screen draw on the eye depth into 16-bit float scene colour (or, with
// acc_scene_colour_any_format, into the base pass's target 0 in R11G11B10_FLOAT), reading the eye's depth and this
// frame's shadow mask.
struct ScreenLightFacts {
    bool enabled = true;  // config.lightEyeLayout
    int level = 0;
    bool dsv = false;
    int rtTop = 0;
    bool rt0 = false, half = false, mask = false;
    unsigned count = 0, instances = 0;
    bool maskThisFrame = false;  // a mask pass drew this frame
    int rt0Format = 0;
    bool depthInput = false, maskInput = false;
    // [experiment] acc_scene_colour_any_format: scene colour known by identity, the texture the base pass drew as its
    // target 0 this frame (`targetIsScene`), in either float format (is_scene_float_format).
    bool anyFormat = false, targetIsScene = false;
};
inline bool screen_light_format(const ScreenLightFacts& f) {
    return f.rt0Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           (f.anyFormat && f.targetIsScene && is_scene_float_format(f.rt0Format));
}
inline Verdict screen_light(const ScreenLightFacts& f, bool explain = false) {
    Verdict v;
    v.explain = explain;
    v.coarse = f.enabled && f.level == 0 && f.dsv && f.rtTop == 1 && f.rt0 && !f.half && !f.mask;
    if (!v.coarse)
        return v;
    if (f.count != 3)
        v.fail("3 vertices", [&] { return Why{"3", std::to_string(f.count)}; });
    if (f.instances != 1)
        v.fail("1 instance", [&] { return Why{"1", std::to_string(f.instances)}; });
    if (!f.maskThisFrame)
        v.fail("a mask pass this frame", [&] { return Why{"a shadow mask drawn", "none this frame"}; });
    if (!screen_light_format(f))
        v.fail("scene colour format", [&] {
            return Why{f.anyFormat ? "R16G16B16A16_FLOAT, or the base pass's target 0 in R11G11B10_FLOAT"
                                   : format_name(DXGI_FORMAT_R16G16B16A16_FLOAT),
                       format_name(f.rt0Format) + (f.targetIsScene ? " (scene colour)" : "")};
        });
    if (!f.depthInput)
        v.fail("eye depth input", [&] { return Why{"the eye's depth read", "none"}; });
    if (!f.maskInput)
        v.fail("shadow mask input", [&] { return Why{"this frame's mask read", "none"}; });
    v.settle();
    return v;
}

// ---- Dispatches (api_focus.cpp hzb_eye) --------------------------------------------------------------------------
// An HZB build's UAV: a 2D texture of neither eye-pair size with a mip chain.
inline bool hzb_uav_shape(bool tex2d, bool eyeSizeClass, unsigned mips) { return tex2d && !eyeSizeClass && mips >= 2; }
struct HzbFacts {
    bool anyUav = false;
    bool uavShape = true;      // every UAV passes hzb_uav_shape
    std::string badUav;        // the first that doesn't
    bool readsKnownHzb = false, readsEyeDepth = false;
    bool eyeDecided = true;    // reading the eye depth: its UV maximum named an eye
};
inline Verdict hzb_build(const HzbFacts& f, bool explain = false) {
    Verdict v;
    v.explain = explain;
    v.coarse = f.anyUav;
    if (!v.coarse)
        return v;
    if (!f.uavShape)
        v.fail("UAV shape", [&] { return Why{"2D, not eye size, 2+ mips", f.badUav}; });
    if (!f.readsKnownHzb && !f.readsEyeDepth)
        v.fail("input", [&] { return Why{"a known HZB or the eye depth", "neither"}; });
    else if (!f.readsKnownHzb && !f.eyeDecided)
        v.fail("eye from the UV maximum", [&] { return Why{"W/BW or (X1+W)/BW", "not found"}; });
    v.settle();
    return v;
}

// ---- The scene's end and the tone pass (api_focus.cpp past_scene, output_pass_eye, reissue_tone) ---------------------
enum SceneEnd { kSceneNotEnded = 0, kSceneEndDlss = 1, kSceneEndTaller = 2 };
inline const char* scene_end_name(int r) {
    return r == kSceneEndDlss ? "ACC's DLSS ran" : r == kSceneEndTaller ? "a target taller than the eye targets" : "none";
}
inline int scene_end(bool accDlssNow, bool haveTexture, unsigned height, float eyeBufferH) {
    if (accDlssNow)
        return kSceneEndDlss;  // ACC's DLSS has run this frame (at DLAA its output is no taller than the eyes)
    if (!haveTexture)
        return kSceneNotEnded;
    return height > eyeBufferH + 0.5f ? kSceneEndTaller : kSceneNotEnded;
}

// An eye's whole-output pass (the tone mapper after ACC's DLSS): its eye, or -1.
inline int output_pass_eye(float vpX, float vpY, float vpW, float vpH, bool haveTexture, unsigned targetW,
                           unsigned targetH, float eyeBufferH) {
    if (vpH <= eyeBufferH || std::fabs(vpY) > 0.5f || !haveTexture)
        return -1;
    if (std::fabs(2 * vpW - targetW) > 2.5f || std::fabs(vpH - targetH) > 1.5f)
        return -1;
    return vpX < 0.5f ? 0 : std::fabs(vpX - vpW) < 2.5f ? 1 : -1;
}

// The tone pass's DrawRectangle by the game's own values (output W x H, upscaled colour cw x ch). `r` 12+ floats.
// `eyeX` (with [experiment] acc_tone_no_gap_target, else < 0): the eye's place in its colour when that colour holds
// both eyes with no gap (FSR's right eye reads its pair-wide upscale at U = the eye's width: its UV bias that x).
inline bool tone_rect(const float* r, double wout, double hout, double cw, double ch, double eyeX = -1) {
    const auto is = [](float v, double want) { return std::fabs(v - want) <= 1e-5 * std::fabs(want); };
    const bool u0 = r[6] == 0 || (eyeX > 0.5 && cw >= 2 * wout - 2.5 && std::fabs(r[6] - eyeX) < 0.5);
    return is(r[0], wout) && is(r[1], hout) && r[2] == 0 && r[3] == 0 && is(r[4], wout) && is(r[5], hout) && u0 &&
           r[7] == 0 && is(r[8], 1 / wout) && is(r[9], 1 / hout) && is(r[10], 1 / cw) && is(r[11], 1 / ch);
}

// ---- Pass records ---------------------------------------------------------------------------------------------------
enum TexFlag : uint32_t { kEyeDepth = 1, kHzb = 2, kShadowMask = 4, kDlssOutput = 8, kSceneColour = 16 };
enum CbFlag : uint32_t { kCbView = 1, kCbEyeW = 2, kCbEyeH = 4, kCbEyeX1 = 8, kCbBufW = 16, kCbBufH = 32, kCbRect = 64 };
struct Tex {
    bool present = false;
    int dim = 2;  // 1 buffer, 2 2D, 3 3D
    unsigned w = 0, h = 0, d = 1;
    int format = 0, viewFormat = 0;
    unsigned mips = 1;
    uint32_t flags = 0;
};
struct Cb {
    unsigned bytes = 0;  // 0: none bound
    uint32_t flags = 0;
};
enum class Kind { kNone, kD, kDI, kDII, kDIinst, kCS };
inline const char* kind_name(Kind k) {
    switch (k) {
        case Kind::kD: return "D";
        case Kind::kDI: return "DI";
        case Kind::kDII: return "DII";
        case Kind::kDIinst: return "DIinst";
        case Kind::kCS: return "CS";
        default: return "none";
    }
}
constexpr int kRecordRts = 8, kRecordUavs = 8, kRecordSrvs = 32, kRecordCbs = 8;
struct PassDesc {
    unsigned index = 0;
    Kind kind = Kind::kNone;
    unsigned count = 0, instances = 0, z = 0;  // vertices/indices and instances, or groups x, y, z
    float vp[4] = {};
    int eye = -1, level = 0;  // the eye whose rectangle the viewport is (full size or halved `level` times)
    bool accDlssNow = false;  // ACC's DLSS evaluated earlier in the frame
    Tex rt[kRecordRts];
    Tex dsv;
    Tex uav[kRecordUavs];
    Tex srv[kRecordSrvs];
    Cb vsCb[kRecordCbs], psCb[kRecordCbs], csCb[kRecordCbs];
    bool depthEnable = false, depthWrite = false;
    int depthFunc = 0;
    bool blend = false;
    std::string role;
    int rt_top() const {
        int n = 0;
        for (int i = 0; i < kRecordRts; ++i)
            if (rt[i].present)
                n = i + 1;
        return n;
    }
    int rt_count() const {
        int n = 0;
        for (const Tex& t : rt)
            n += t.present ? 1 : 0;
        return n;
    }
    bool any_srv(uint32_t flag) const {
        for (const Tex& t : srv)
            if (t.present && (t.flags & flag))
                return true;
        return false;
    }
};

inline std::string tex_flags(uint32_t f) {
    std::string s;
    const auto add = [&](uint32_t bit, const char* n) {
        if (f & bit)
            s += (s.empty() ? "" : "+") + std::string(n);
    };
    add(kEyeDepth, "eyedepth");
    add(kHzb, "hzb");
    add(kShadowMask, "mask");
    add(kDlssOutput, "dlss");
    add(kSceneColour, "scene");
    return s;
}
inline std::string cb_flags(uint32_t f) {
    std::string s;
    const auto add = [&](uint32_t bit, const char* n) {
        if (f & bit)
            s += (s.empty() ? "" : "+") + std::string(n);
    };
    add(kCbView, "view");
    add(kCbEyeW, "W");
    add(kCbEyeH, "H");
    add(kCbEyeX1, "X1");
    add(kCbBufW, "BW");
    add(kCbBufH, "BH");
    add(kCbRect, "rect");
    return s;
}
inline uint32_t parse_flags(const std::string& s) {
    uint32_t f = 0;
    size_t at = 0;
    while (at <= s.size()) {
        const size_t end = std::min(s.find('+', at), s.size());
        const std::string w = s.substr(at, end - at);
        f |= w == "eyedepth" ? kEyeDepth : w == "hzb" ? kHzb : w == "mask" ? kShadowMask : w == "dlss" ? kDlssOutput
             : w == "scene" ? kSceneColour : w == "view" ? kCbView : w == "W" ? kCbEyeW : w == "H" ? kCbEyeH
             : w == "X1" ? kCbEyeX1 : w == "BW" ? kCbBufW : w == "BH" ? kCbBufH : w == "rect" ? kCbRect : 0u;
        at = end + 1;
    }
    return f;
}

inline std::string pass_line(const PassDesc& p) {
    std::string s;
    char t[160];
    std::snprintf(t, sizeof(t), "pass i=%u kind=%s count=%u inst=%u z=%u vp=%g,%g,%g,%g eye=%d level=%d dlss=%d", p.index,
                  kind_name(p.kind), p.count, p.instances, p.z, p.vp[0], p.vp[1], p.vp[2], p.vp[3], p.eye, p.level,
                  p.accDlssNow ? 1 : 0);
    s += t;
    const auto flags = [](uint32_t f) { return f ? ":" + tex_flags(f) : std::string(); };
    for (int i = 0; i < kRecordRts; ++i)
        if (p.rt[i].present) {
            std::snprintf(t, sizeof(t), " rt%d=%ux%u:%d:%d:%u", i, p.rt[i].w, p.rt[i].h, p.rt[i].format, p.rt[i].viewFormat,
                          p.rt[i].mips);
            s += t + flags(p.rt[i].flags);
        }
    if (p.dsv.present) {
        std::snprintf(t, sizeof(t), " dsv=%ux%u:%d", p.dsv.w, p.dsv.h, p.dsv.format);
        s += t + flags(p.dsv.flags);
    } else {
        s += " dsv=none";
    }
    for (int i = 0; i < kRecordUavs; ++i)
        if (p.uav[i].present) {
            if (p.uav[i].dim == 3)
                std::snprintf(t, sizeof(t), " uav%d=%ux%ux%u:%d:%u", i, p.uav[i].w, p.uav[i].h, p.uav[i].d, p.uav[i].format,
                              p.uav[i].mips);
            else
                std::snprintf(t, sizeof(t), " uav%d=%ux%u:%d:%u", i, p.uav[i].w, p.uav[i].h, p.uav[i].format, p.uav[i].mips);
            s += t + flags(p.uav[i].flags);
        }
    for (int i = 0; i < kRecordSrvs; ++i)
        if (p.srv[i].present) {
            const Tex& x = p.srv[i];
            if (x.dim == 3)
                std::snprintf(t, sizeof(t), " srv%d=3:%ux%ux%u:%d:%u", i, x.w, x.h, x.d, x.format, x.mips);
            else
                std::snprintf(t, sizeof(t), " srv%d=%d:%ux%u:%d:%u", i, x.dim, x.w, x.h, x.format, x.mips);
            s += t + flags(x.flags);
        }
    const auto cbs = [&](const char* stage, const Cb (&c)[kRecordCbs]) {
        for (int i = 0; i < kRecordCbs; ++i)
            if (c[i].bytes) {
                std::snprintf(t, sizeof(t), " %scb%d=%u", stage, i, c[i].bytes);
                s += t;
                if (c[i].flags)
                    s += ":" + cb_flags(c[i].flags);
            }
    };
    cbs("vs", p.vsCb);
    cbs("ps", p.psCb);
    cbs("cs", p.csCb);
    std::snprintf(t, sizeof(t), " ds=%d,%d,%d blend=%d role=%s", p.depthEnable ? 1 : 0, p.depthWrite ? 1 : 0, p.depthFunc,
                  p.blend ? 1 : 0, p.role.empty() ? "none" : p.role.c_str());
    s += t;
    return s;
}

inline std::vector<std::string> split(const std::string& s, char c) {
    std::vector<std::string> out;
    size_t at = 0;
    while (true) {
        const size_t end = s.find(c, at);
        out.push_back(s.substr(at, end == std::string::npos ? std::string::npos : end - at));
        if (end == std::string::npos)
            break;
        at = end + 1;
    }
    return out;
}
inline bool parse_size(const std::string& s, unsigned& w, unsigned& h, unsigned* d = nullptr) {
    const std::vector<std::string> p = split(s, 'x');
    if (p.size() < 2)
        return false;
    w = static_cast<unsigned>(std::strtoul(p[0].c_str(), nullptr, 10));
    h = static_cast<unsigned>(std::strtoul(p[1].c_str(), nullptr, 10));
    if (d)
        *d = p.size() > 2 ? static_cast<unsigned>(std::strtoul(p[2].c_str(), nullptr, 10)) : 1;
    return true;
}
// One "pass ..." line back into a PassDesc (false: not a pass line).
inline bool parse_pass_line(const std::string& line, PassDesc& p) {
    p = PassDesc{};
    if (line.compare(0, 5, "pass ") != 0)
        return false;
    for (const std::string& tok : split(line.substr(5), ' ')) {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string k = tok.substr(0, eq), v = tok.substr(eq + 1);
        const std::vector<std::string> f = split(v, ':');
        const auto ui = [](const std::string& x) { return static_cast<unsigned>(std::strtoul(x.c_str(), nullptr, 10)); };
        const auto in = [](const std::string& x) { return static_cast<int>(std::strtol(x.c_str(), nullptr, 10)); };
        if (k == "i")
            p.index = ui(v);
        else if (k == "kind")
            p.kind = v == "D" ? Kind::kD : v == "DI" ? Kind::kDI : v == "DII" ? Kind::kDII : v == "DIinst" ? Kind::kDIinst
                     : v == "CS" ? Kind::kCS : Kind::kNone;
        else if (k == "count")
            p.count = ui(v);
        else if (k == "inst")
            p.instances = ui(v);
        else if (k == "z")
            p.z = ui(v);
        else if (k == "vp") {
            const std::vector<std::string> c = split(v, ',');
            for (size_t i = 0; i < 4 && i < c.size(); ++i)
                p.vp[i] = static_cast<float>(std::atof(c[i].c_str()));
        } else if (k == "eye")
            p.eye = in(v);
        else if (k == "level")
            p.level = in(v);
        else if (k == "dlss")
            p.accDlssNow = v == "1";
        else if (k.compare(0, 2, "rt") == 0 && f.size() >= 4) {
            const int i = in(k.substr(2));
            if (i < 0 || i >= kRecordRts)
                continue;
            Tex& x = p.rt[i];
            x.present = parse_size(f[0], x.w, x.h);
            x.format = in(f[1]);
            x.viewFormat = in(f[2]);
            x.mips = ui(f[3]);
            x.flags = f.size() > 4 ? parse_flags(f[4]) : 0;
        } else if (k == "dsv") {
            if (v == "none" || f.size() < 2)
                continue;
            p.dsv.present = parse_size(f[0], p.dsv.w, p.dsv.h);
            p.dsv.format = in(f[1]);
            p.dsv.flags = f.size() > 2 ? parse_flags(f[2]) : 0;
        } else if (k.compare(0, 3, "uav") == 0 && f.size() >= 3) {
            const int i = in(k.substr(3));
            if (i < 0 || i >= kRecordUavs)
                continue;
            Tex& x = p.uav[i];
            x.present = parse_size(f[0], x.w, x.h, &x.d);
            x.dim = split(f[0], 'x').size() > 2 ? 3 : 2;
            x.format = in(f[1]);
            x.mips = ui(f[2]);
            x.flags = f.size() > 3 ? parse_flags(f[3]) : 0;
        } else if (k.compare(0, 3, "srv") == 0 && f.size() >= 4) {
            const int i = in(k.substr(3));
            if (i < 0 || i >= kRecordSrvs)
                continue;
            Tex& x = p.srv[i];
            x.dim = in(f[0]);
            x.present = parse_size(f[1], x.w, x.h, &x.d);
            x.format = in(f[2]);
            x.mips = ui(f[3]);
            x.flags = f.size() > 4 ? parse_flags(f[4]) : 0;
        } else if ((k.compare(0, 4, "vscb") == 0 || k.compare(0, 4, "pscb") == 0 || k.compare(0, 4, "cscb") == 0) &&
                   !f.empty()) {
            const int i = in(k.substr(4));
            if (i < 0 || i >= kRecordCbs)
                continue;
            Cb& c = (k[0] == 'v' ? p.vsCb : k[0] == 'p' ? p.psCb : p.csCb)[i];
            c.bytes = ui(f[0]);
            c.flags = f.size() > 1 ? parse_flags(f[1]) : 0;
        } else if (k == "ds") {
            const std::vector<std::string> c = split(v, ',');
            p.depthEnable = !c.empty() && c[0] == "1";
            p.depthWrite = c.size() > 1 && c[1] == "1";
            p.depthFunc = c.size() > 2 ? in(c[2]) : 0;
        } else if (k == "blend")
            p.blend = v == "1";
        else if (k == "role")
            p.role = v == "none" ? "" : v;
    }
    return true;
}

}  // namespace acc::pass_classify
