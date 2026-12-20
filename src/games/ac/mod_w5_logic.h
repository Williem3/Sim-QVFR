// Assetto Corsa's mod: W5's pure parts, no Direct3D (the tests run them alone). Built with the SDK alone.
//
// W5 (`ac_w5`, on top of W1..W4): Sim-QVFR's own multi-view by instancing ("SMVR") made ready for the headset, beside
// NVIDIA's multi-view rendering. Instancing draws the second view (W2's focus view) as the second instance of each scene
// draw (the vertex shader's instanced twin picks the viewport), which works for the four direct draws only. Anything else
// would be missing from the focus view: a visible hole. The stock capture's census (frame 97, per eye, scene draws into
// the multisampled targets): 464 DrawIndexed, 17 Draw, 13 DrawInstanced (one instance each), 4 DrawInstancedIndirect
// (one of them 499,308 vertices: Custom Shaders Patch's GPU-driven geometry), no per-instance input layout, no geometry,
// hull or domain shader, no DrawAuto: 494 of 498 (99.2%) doubled by instancing, the 4 indirect ones not.
//
// So W5 adds:
//  - the redraw: a scene draw instancing can't double (an indirect draw or DrawAuto, a geometry/hull/domain shader bound,
//    a vertex shader with no twin, a per-instance layout without its twin) is drawn a second time right after the game's
//    own (draw_call_after: all its arguments, the indirect buffer and offset too) for the second view alone: the game's
//    own vertex shader and state, one viewport that maps the eye onto the focus view (the eye's viewport scaled by the
//    focus density and moved so the focus box lands on the focus viewport: the same pixels the twin's remap gives), a
//    scissor on the focus viewport (the game's rasterizer state with the scissor on), its pixel shader's pixel-position
//    twin. No instance count to double, so no argument buffer to rewrite; the cost is one more draw call;
//  - the census: every scene draw by kind and how it was drawn (doubled by the backend, redrawn, eye alone), and the draws
//    left to the eye alone named (vertex shader, kind, why, count a frame): the verdict CHECKs on any;
//  - the backend line (which and why), the live A/B (`ac_w5_ab_frames`: NVIDIA's and instancing alternating in blocks of
//    frames, GPU and CPU time and compares per backend) and the same-session fallback test (`ac_w5_refuse_after`: NVIDIA's
//    two views "refuse" at the first doubled draw after that many frames: instancing takes the same draw and the rest of
//    the session, no draw lost);
//  - "W5: ... -> PASS|CHECK (...)".
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "mod_probe_logic.h"
#include "mod_w1_logic.h"

namespace acmod {

// ---- Settings ----

struct W5Settings {
    bool on = true;            // ac_w5 (0.9.0: on by default; 0 ini only): the redraw of what instancing can't double,
                               // the layout probe, the census (the backend line and verdict with ac_checks)
    bool redraw = true;        // ac_w5_redraw (ini only): 0 leaves what instancing can't double to the eye alone (0.7.0)
    uint32_t abFrames = 0;     // ac_w5_ab_frames (ini only): > 0: NVIDIA's and instancing alternate in blocks of this
                               // many frames (needs both: an RTX card, ac_w1_instancing ignored)
    uint64_t refuseAfter = 0;  // ac_w5_refuse_after (ini only): > 0: NVIDIA's two views refused (on purpose) at the first
                               // doubled draw after this many frames of the session: the same-session fallback's test
    bool layoutProbe = true;   // ac_w5_layout_probe (ini only, 0.8.1): a layout made before the device was seen measured
                               // (mod_layout_probe.h): per-vertex doubles; 0: redrawn as 0.8.0
    static constexpr uint32_t kMinAbFrames = 30, kMaxAbFrames = 100000;
};

inline W5Settings w5_settings(int on, int redraw = -1, long long abFrames = -1, long long refuseAfter = -1,
                              int layoutProbe = -1) {
    W5Settings s;
    if (layoutProbe >= 0)
        s.layoutProbe = layoutProbe != 0;
    if (on >= 0)
        s.on = on != 0;
    if (redraw >= 0)
        s.redraw = redraw != 0;
    if (abFrames > 0)
        s.abFrames = static_cast<uint32_t>(
            std::clamp<long long>(abFrames, W5Settings::kMinAbFrames, W5Settings::kMaxAbFrames));
    if (refuseAfter > 0)
        s.refuseAfter = static_cast<uint64_t>(refuseAfter);
    return s;
}

// The backends: 0 NVIDIA's multi-view rendering, 1 instancing.
inline constexpr int kW5Nvidia = 0, kW5Instancing = 1;
inline const char* w5_backend_name(int b) { return b == kW5Nvidia ? "NVIDIA's multi-view rendering" : "instancing"; }

// The A/B: the backend of a frame (blocks of `block` frames, NVIDIA's first); -1 without an A/B.
inline int w5_ab_backend(uint64_t frame, uint32_t block) {
    return block ? static_cast<int>((frame / block) & 1u) : -1;
}

// The refusal test with the A/B (0.8.1): NVIDIA's two views are refused at the first doubled draw once `refuseAfter`
// frames of the session are done, in a frame drawn by NVIDIA's (the A/B's blocks alternate, NVIDIA's first): that frame,
// counted as the A/B counts them (from 0: the frame `refuseAfter` itself when NVIDIA's draws it). From the refusal on,
// instancing only: the A/B stops.
inline uint64_t w5_refusal_frame(uint64_t refuseAfter, uint32_t block) {
    uint64_t f = refuseAfter;
    if (block && w5_ab_backend(f, block) != kW5Nvidia)
        f = (f / block + 1) * block;  // the next block (NVIDIA's)
    return f;
}

// ---- The draws ----

// The draw kinds (SQVFR_D3D11_* entries 2-7, 19), as the census counts them.
inline constexpr int kW5Kinds = 8;
inline int w5_kind(int32_t entry) {
    switch (entry) {
        case 2: return 0;   // DrawIndexed
        case 3: return 1;   // Draw
        case 4: return 2;   // DrawIndexedInstanced
        case 5: return 3;   // DrawInstanced
        case 6: return 4;   // DrawIndexedInstancedIndirect
        case 7: return 5;   // DrawInstancedIndirect
        case 19: return 6;  // DrawAuto
        default: return 7;
    }
}
inline const char* w5_kind_name(int k) {
    static const char* const names[kW5Kinds] = {"DrawIndexed",
                                                "Draw",
                                                "DrawIndexedInstanced",
                                                "DrawInstanced",
                                                "DrawIndexedInstancedIndirect",
                                                "DrawInstancedIndirect",
                                                "DrawAuto",
                                                "other"};
    return k >= 0 && k < kW5Kinds ? names[k] : "other";
}

// How a scene draw reached the second view.
enum class W5Way : int { Doubled = 0, Redrawn = 1, EyeAlone = 2, Count = 3 };

// The reasons a draw is redrawn rather than doubled (instancing's limits; NVIDIA's too for the stages and missing twins).
inline bool w5_redrawable(W1Skip why) {
    return why == W1Skip::Indirect || why == W1Skip::Stages || why == W1Skip::VsUnseen || why == W1Skip::VsRefused ||
           why == W1Skip::Layout || why == W1Skip::LayoutUnknown || why == W1Skip::FenceRedraw;
}

struct W5Census {
    uint64_t n[kW5Kinds][static_cast<int>(W5Way::Count)] = {};
    void add(int32_t entry, W5Way way) { ++n[w5_kind(entry)][static_cast<int>(way)]; }
    uint64_t total(W5Way way) const {
        uint64_t t = 0;
        for (int k = 0; k < kW5Kinds; ++k)
            t += n[k][static_cast<int>(way)];
        return t;
    }
    uint64_t all() const { return total(W5Way::Doubled) + total(W5Way::Redrawn) + total(W5Way::EyeAlone); }
    // "DrawIndexed 464.0 a frame (doubled 464.0), ..." for the kinds seen.
    std::string text(uint64_t frames) const {
        const double f = frames ? static_cast<double>(frames) : 1.0;
        std::string s;
        for (int k = 0; k < kW5Kinds; ++k) {
            const uint64_t d = n[k][0], r = n[k][1], e = n[k][2];
            if (!(d + r + e))
                continue;
            s += printf_string("%s%s %.1f a frame (doubled %.1f, redrawn %.1f, eye alone %.1f)", s.empty() ? "" : "; ",
                               w5_kind_name(k), static_cast<double>(d + r + e) / f, static_cast<double>(d) / f,
                               static_cast<double>(r) / f, static_cast<double>(e) / f);
        }
        return s.empty() ? std::string("no scene draw") : s;
    }
};

// The draws left to the eye alone (a hole in the focus view): by vertex shader, kind and why.
struct W5LeftOut {
    struct Item {
        uint64_t vs = 0;  // the vertex shader's hash (the service's name), 0: none or not identified
        int kind = 7;
        W1Skip why = W1Skip::None;
        uint64_t count = 0;
    };
    std::vector<Item> items;
    uint64_t dropped = 0;  // past kMax distinct entries: counted only
    static constexpr size_t kMax = 64;
    void add(uint64_t vs, int32_t entry, W1Skip why) {
        const int k = w5_kind(entry);
        for (Item& i : items)
            if (i.vs == vs && i.kind == k && i.why == why) {
                ++i.count;
                return;
            }
        if (items.size() >= kMax) {
            ++dropped;
            return;
        }
        Item n;
        n.vs = vs;
        n.kind = k;
        n.why = why;
        n.count = 1;
        items.push_back(n);
    }
    uint64_t total() const {
        uint64_t t = dropped;
        for (const Item& i : items)
            t += i.count;
        return t;
    }
    // The largest first, at most `most` of them: "vertex shader <hash> (DrawInstancedIndirect, <why>) 4.00 a frame".
    std::string text(uint64_t frames, size_t most = 8) const {
        if (items.empty() && !dropped)
            return "none";
        std::vector<Item> v = items;
        std::sort(v.begin(), v.end(), [](const Item& a, const Item& b) { return a.count > b.count; });
        const double f = frames ? static_cast<double>(frames) : 1.0;
        std::string s;
        for (size_t i = 0; i < v.size() && i < most; ++i)
            s += printf_string("%svertex shader %s (%s, %s) %.2f a frame", s.empty() ? "" : "; ",
                               v[i].vs ? printf_string("%08x%08x", static_cast<unsigned>(v[i].vs & 0xffffffffu),
                                                       static_cast<unsigned>(v[i].vs >> 32))
                                             .c_str()
                                       : "?",
                               w5_kind_name(v[i].kind), w1_skip_name(v[i].why), static_cast<double>(v[i].count) / f);
        if (v.size() > most)
            s += printf_string("; %zu more", v.size() - most);
        if (dropped)
            s += printf_string("; %llu more draws past %zu kinds", static_cast<unsigned long long>(dropped), kMax);
        return s;
    }
};

// ---- The view-1 viewport of a redrawn draw ----

// The second view's viewport for a draw drawn with the game's own vertex shader: the game's viewport `vp` (x, y, w, h)
// mapped by the affine map eye pixel -> second-view pixel that takes the eye rectangle `from` (x, y, w, h) onto `to`
// (x, y, w, h): W1 (the room repeats the eye: `to` = `from` moved right by the asked width), W2 (the focus box `f` onto
// the focus viewport `fv`: the eye scaled by the focus density). False: outside Direct3D 11's viewport bounds
// (-32768..32767), or a degenerate rectangle.
inline bool w5_view1_viewport(const float (&vp)[4], const float (&from)[4], const float (&to)[4], float (&out)[4]) {
    if (!(from[2] > 0) || !(from[3] > 0) || !(to[2] > 0) || !(to[3] > 0))
        return false;
    const double sx = static_cast<double>(to[2]) / from[2], sy = static_cast<double>(to[3]) / from[3];
    const double x = to[0] + (static_cast<double>(vp[0]) - from[0]) * sx;
    const double y = to[1] + (static_cast<double>(vp[1]) - from[1]) * sy;
    const double w = vp[2] * sx, h = vp[3] * sy;
    if (!(w > 0) || !(h > 0) || x < -32768.0 || y < -32768.0 || x + w > 32767.0 || y + h > 32767.0)
        return false;
    out[0] = static_cast<float>(x);
    out[1] = static_cast<float>(y);
    out[2] = static_cast<float>(w);
    out[3] = static_cast<float>(h);
    return true;
}

// A scissor rect (left, top, right, bottom) cut to `clip`; false when nothing is left.
inline bool w5_clip_rect(long (&r)[4], const long (&clip)[4]) {
    r[0] = std::max(r[0], clip[0]);
    r[1] = std::max(r[1], clip[1]);
    r[2] = std::min(r[2], clip[2]);
    r[3] = std::min(r[3], clip[3]);
    return r[2] > r[0] && r[3] > r[1];
}

// 0.8.1: the layouts made before the device was seen, as the probe measured them (mod_layout_probe.h).
inline std::string w5_layouts_text(uint64_t probes, uint64_t perVertex, uint64_t perInstance, uint64_t readsNothing,
                                   uint64_t noEcho, uint64_t failed, uint64_t pairs) {
    if (!pairs)
        return "";
    const uint64_t back = perVertex + perInstance + failed;
    return printf_string("input layouts made before the device was seen, with the vertex shaders drawn through them: %llu "
                         "pairs; measured %llu (%llu per-vertex: doubled; %llu per-instance: redrawn; %llu failed: "
                         "redrawn), %llu not back yet; %llu whose shader reads nothing from its layout (doubled); %llu "
                         "whose shader has no input echo (redrawn)",
                         static_cast<unsigned long long>(pairs), static_cast<unsigned long long>(back),
                         static_cast<unsigned long long>(perVertex), static_cast<unsigned long long>(perInstance),
                         static_cast<unsigned long long>(failed),
                         static_cast<unsigned long long>(probes > back ? probes - back : 0),
                         static_cast<unsigned long long>(readsNothing), static_cast<unsigned long long>(noEcho));
}

// ---- Per backend ----

struct W5Backend {
    uint64_t frames = 0;          // frames this backend drew
    uint64_t sceneDraws = 0, doubled = 0, redrawn = 0, eyeAlone = 0;
    double cpuMs = 0;             // W1/W5's own CPU time (the observers, the draws in the game's place, the redraws)
    double sceneCpuMs = 0;        // the render thread's wall time over the eyes' scene parts (the game's calls with ours)
    uint64_t sceneCpuFrames = 0;
    double gpuMs = 0;             // the eyes' scene parts' GPU time (timed frames with the second view)
    uint64_t gpuFrames = 0;
    uint64_t comparePass = 0, compareFail = 0;  // W3's compares of its frames (the room vs the eye, the focus picture)
    uint64_t redrawnWhy[static_cast<uint32_t>(W1Skip::Count)] = {};  // 0.8.1: the redrawn draws by reason
    double share() const {
        return sceneDraws ? 100.0 * static_cast<double>(doubled + redrawn) / static_cast<double>(sceneDraws) : 0;
    }
};

struct W5Tally {
    int backend = kW5Nvidia;       // in use now
    std::string why;               // why that backend
    bool nvidiaThere = false;      // NVIDIA's two views and twins on this device
    bool instancedThere = false;   // instanced twins attached
    bool ab = false;               // the A/B ran
    uint32_t abFrames = 0;
    uint64_t switches = 0;
    bool refuseTest = false;       // ac_w5_refuse_after set
    uint64_t refuseAfter = 0;
    bool fellBack = false;         // NVIDIA's refused (on purpose or not): instancing since
    uint64_t fellBackFrame = 0;
    uint64_t afterFallBack = 0;    // scene draws doubled or redrawn by instancing after the fallback
    bool redraw = true;
    W5Backend b[2];
    W5Census census;
    W5LeftOut left;
    uint64_t frames = 0;
    bool comparesWanted = true;    // W3's compares on (ac_w3): needed per backend
    std::string layouts;           // 0.8.1: the layouts made before the device was seen, as measured (empty: none met)
};

inline constexpr uint64_t kW5MinComparesPerBackend = 2;
inline constexpr uint64_t kW5MinFramesPerBackend = 300;  // a backend that ran this long must have its compares

// 0.8.1: "; redrawn by reason: indirect or DrawAuto with instancing 8.9%, ..." (shares of the backend's scene draws).
inline std::string w5_redrawn_text(const W5Backend& b) {
    if (!b.redrawn || !b.sceneDraws)
        return "";
    std::string s;
    for (uint32_t i = 1; i < static_cast<uint32_t>(W1Skip::Count); ++i)
        if (b.redrawnWhy[i])
            s += printf_string("%s%s %llu (%.1f%%)", s.empty() ? "" : ", ", w1_skip_name(static_cast<W1Skip>(i)),
                               static_cast<unsigned long long>(b.redrawnWhy[i]),
                               100.0 * static_cast<double>(b.redrawnWhy[i]) / static_cast<double>(b.sceneDraws));
    return s.empty() ? s : "; redrawn by reason: " + s;
}

inline std::string w5_backend_text(const W5Backend& b, const char* name) {
    if (!b.frames)
        return printf_string("%s: not run", name);
    return printf_string(
        "%s: %llu frames, %.1f%% of %llu scene draws to the second view (%llu doubled, %llu redrawn, %llu eye alone); GPU "
        "(the eyes' scene parts) %s; CPU: its own %.3f ms a frame, the scene parts' submission %s; compares %llu/%llu PASS",
        name, static_cast<unsigned long long>(b.frames), b.share(), static_cast<unsigned long long>(b.sceneDraws),
        static_cast<unsigned long long>(b.doubled), static_cast<unsigned long long>(b.redrawn),
        static_cast<unsigned long long>(b.eyeAlone),
        b.gpuFrames ? printf_string("%.3f ms a frame (%llu timed)", b.gpuMs / static_cast<double>(b.gpuFrames),
                                    static_cast<unsigned long long>(b.gpuFrames))
                          .c_str()
                    : "not timed",
        b.frames ? b.cpuMs / static_cast<double>(b.frames) : 0.0,
        b.sceneCpuFrames ? printf_string("%.3f ms a frame", b.sceneCpuMs / static_cast<double>(b.sceneCpuFrames)).c_str()
                         : "not timed",
        static_cast<unsigned long long>(b.comparePass), static_cast<unsigned long long>(b.comparePass + b.compareFail)) +
           w5_redrawn_text(b);
}

// "W5: <backend> (<why>) ... -> PASS" or "-> CHECK (...)". PASS: no scene draw left to the eye alone (each named
// otherwise), every backend that ran 300 frames or more with its W3 compares (2 at least, all PASS), and with the refusal
// test the fallback seen and instancing drawing after it.
inline std::string w5_verdict(const W5Tally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    const uint64_t left = t.left.total();
    if (left)
        fail(printf_string("%llu scene draws left to the eye alone (holes in the focus view): %s",
                           static_cast<unsigned long long>(left), t.left.text(t.frames).c_str()));
    if (!t.census.all())
        fail("no scene draw seen");
    for (int k = 0; k < 2; ++k) {
        const W5Backend& b = t.b[k];
        if (b.compareFail)
            fail(printf_string("%s: %llu compares failed", w5_backend_name(k), static_cast<unsigned long long>(b.compareFail)));
        if (t.comparesWanted && b.frames >= kW5MinFramesPerBackend && b.comparePass < kW5MinComparesPerBackend)
            fail(printf_string("%s: too few compares (%llu PASS, %llu wanted)", w5_backend_name(k),
                               static_cast<unsigned long long>(b.comparePass),
                               static_cast<unsigned long long>(kW5MinComparesPerBackend)));
    }
    if (t.ab && (!t.b[0].frames || !t.b[1].frames))
        fail("the A/B didn't run both backends");
    if (t.refuseTest && !t.fellBack)
        fail(printf_string("the refusal test (after %llu frames) didn't happen", static_cast<unsigned long long>(t.refuseAfter)));
    if (t.refuseTest && t.fellBack && !t.afterFallBack)
        fail("no scene draw reached the second view by instancing after the fallback");
    pass = failed.empty();
    std::string cost;
    if (t.b[0].gpuFrames && t.b[1].gpuFrames) {
        const double g0 = t.b[0].gpuMs / static_cast<double>(t.b[0].gpuFrames),
                     g1 = t.b[1].gpuMs / static_cast<double>(t.b[1].gpuFrames);
        const double c0 = t.b[0].frames ? t.b[0].cpuMs / static_cast<double>(t.b[0].frames) : 0,
                     c1 = t.b[1].frames ? t.b[1].cpuMs / static_cast<double>(t.b[1].frames) : 0;
        cost = printf_string("; instancing vs NVIDIA's: GPU %+.3f ms, own CPU %+.3f ms a frame", g1 - g0, c1 - c0);
        if (t.b[0].sceneCpuFrames && t.b[1].sceneCpuFrames)
            cost += printf_string(", the scene parts' submission %+.3f ms",
                                  t.b[1].sceneCpuMs / static_cast<double>(t.b[1].sceneCpuFrames) -
                                      t.b[0].sceneCpuMs / static_cast<double>(t.b[0].sceneCpuFrames));
    }
    return printf_string(
        "W5: %s (%s)%s%s; the draws instancing can't double %s; scene draws by kind: %s; %s; %s%s%s; eye alone: %s -> %s",
        w5_backend_name(t.backend), t.why.c_str(),
        t.ab ? printf_string("; A/B every %u frames (%llu switches)", t.abFrames, static_cast<unsigned long long>(t.switches))
                   .c_str()
             : "",
        t.fellBack ? printf_string("; NVIDIA's REFUSED at frame %llu%s: instancing since (%llu scene draws after)",
                                   static_cast<unsigned long long>(t.fellBackFrame),
                                   t.refuseTest ? " (ac_w5_refuse_after: the test)" : "",
                                   static_cast<unsigned long long>(t.afterFallBack))
                         .c_str()
                   : (t.refuseTest ? "; the refusal test armed, not reached" : ""),
        t.redraw ? "redrawn for the second view (ac_w5_redraw 1)" : "left to the eye alone (ac_w5_redraw 0)",
        t.census.text(t.frames).c_str(), w5_backend_text(t.b[0], "NVIDIA's").c_str(),
        w5_backend_text(t.b[1], "instancing").c_str(), cost.c_str(),
        t.layouts.empty() ? "" : ("; " + t.layouts).c_str(), left ? t.left.text(t.frames).c_str() : "none",
        pass ? "PASS (every scene draw reaches the focus view; the compares agree per backend)"
             : ("CHECK (" + failed + ")").c_str());
}

}  // namespace acmod
