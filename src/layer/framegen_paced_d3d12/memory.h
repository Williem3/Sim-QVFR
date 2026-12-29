// The D3D12 paced frame generator's memory: what its stand-ins will take for a session, from what is known when the
// session starts (the layer's composed output at native x focus density, the game's eye target as its layout offers
// it, the focus layer's chain, the layer's own panels), and what a swapchain's stand-ins really take. No device or
// runtime, so tests/framegen_paced_d3d12_test.cpp checks it against made-up headsets.
//
// What can't be known at the start is marked as a guess and logged as one: the game's own resolution setting (it may
// scale its eye target), the texel size before the game names its format (4 bytes assumed), the game's other swapchains
// (none assumed).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "quad/output_density.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

// D3D12 places each committed texture on 64 KiB (the default alignment for textures that aren't MSAA).
inline constexpr uint64_t kPlacement = 65536;

inline uint64_t texture_bytes(uint64_t w, uint64_t h, uint64_t slices, uint64_t bytesPerTexel) {
    const uint64_t raw = w * h * slices * bytesPerTexel;
    return (raw + kPlacement - 1) / kPlacement * kPlacement;
}

// A swapchain format's texel (DXGI_FORMAT values; 0: not one a game's colour or depth swapchain has, 4 assumed).
inline uint32_t bytes_per_texel(int64_t format) {
    switch (format) {
        case 2:   // R32G32B32A32_FLOAT
            return 16;
        case 9:   // R16G16B16A16_TYPELESS
        case 10:  // R16G16B16A16_FLOAT
        case 11:  // R16G16B16A16_UNORM
        case 20:  // D32_FLOAT_S8X24_UINT
            return 8;
        case 24:  // R10G10B10A2_UNORM
        case 26:  // R11G11B10_FLOAT
        case 27:  // R8G8B8A8_TYPELESS
        case 28:  // R8G8B8A8_UNORM
        case 29:  // R8G8B8A8_UNORM_SRGB
        case 40:  // D32_FLOAT
        case 45:  // D24_UNORM_S8_UINT
        case 87:  // B8G8R8A8_UNORM
        case 90:  // B8G8R8A8_TYPELESS
        case 91:  // B8G8R8A8_UNORM_SRGB
            return 4;
        case 55:  // D16_UNORM
            return 2;
        default:
            return 0;
    }
}

// A swapchain's stand-ins as planned.
struct ChainPlan {
    std::string what;
    uint32_t w = 0, h = 0, slices = 1, images = 2, bytesPerTexel = 4;
    bool guess = false;  // a size or a format the start can't know
    uint64_t bytes() const { return images * texture_bytes(w, h, slices, bytesPerTexel); }
};

inline uint64_t plan_bytes(const std::vector<ChainPlan>& chains) {
    uint64_t sum = 0;
    for (const ChainPlan& c : chains) sum += c.bytes();
    return sum;
}

// What the session start knows.
struct SessionShape {
    uint32_t nativeW = 0, nativeH = 0;             // the headset's eye
    uint32_t maxW = 0, maxH = 0;                   // its largest image rect
    int outputDensityMax = 100;                    // [quad] output_density_max, percent
    double focusFraction = 0.35, focusY = 0.35;    // the focus box's share of the eye
    double outer = 1, focus = 1, focusHeight = 1;  // the launch layout, in native eye widths and heights
    double cropWidth = 1, cropHeight = 1;
    bool fixedOutput = false;                             // wmr fixed output: the output at the native eye
    bool focusLayer = false;                              // the focus views as a layer of their own
    bool composed = true;                                 // the layer composes the eyes (its output chain shown)
    uint32_t panelW = 0, panelH = 0, osdW = 0, osdH = 0;  // the layer's menu and overlay
    int images = 2;                                       // stand-ins a swapchain
    bool warps = false;                                   // framegen_paced_picture=paced: the warp's maps too
};

inline uint32_t scaled(uint32_t native, double times) {
    const double v = (double)native * times;
    return v < 1 ? 1u : (uint32_t)(v + 0.5);
}

// The session's swapchains as the layer will make them.
inline std::vector<ChainPlan> plan_session(const SessionShape& s) {
    std::vector<ChainPlan> out;
    const auto add = [&](const char* what, uint32_t w, uint32_t h, bool guess) {
        if (w && h) out.push_back({what, w, h, 1, (uint32_t)s.images, 4, guess});
    };
    // The warp's own textures (warp.cpp), made once: images = maps of that size, bytes a texel each.
    const auto maps = [&](const char* what, uint32_t w, uint32_t h, uint32_t count, uint32_t texel) {
        if (w && h) out.push_back({what, w, h, 1, count, texel, true});
    };
    // The game's eye target: two eyes side by side, each the layout's eye (its own resolution setting may scale it).
    const double eyeW = s.outer * s.cropWidth + s.focus, eyeH = std::max(s.outer * s.cropHeight, s.focusHeight);
    add("the game's eye target", 2 * scaled(s.nativeW, eyeW), scaled(s.nativeH, eyeH), true);
    if (s.composed) {
        // The layer's output, as quad_adopt_chain makes it (views4_output_chain): native x the focus density, capped.
        double density = 1;
        if (s.focusFraction > 0) density = std::max(density, s.focus / s.focusFraction);
        if (s.focusY > 0) density = std::max(density, s.focusHeight / s.focusY);
        const OutputChainSize o = output_chain_size(s.nativeW, s.nativeH, s.maxW, s.maxH, s.outputDensityMax, 0,
                                                    density, 1, false, s.fixedOutput);
        add("the layer's output", 2 * o.eyeW, o.eyeH, false);
        if (s.warps) {
            // A push (R16G16 float) and a landing map (R32 uint) per view at its vectors' size (the game's render
            // size: a guess); the focus vectors at the output's density (both 4 bytes); the eyes' tone at half size,
            // two each (R8).
            maps("the warp's outer maps", scaled(s.nativeW, s.outer * s.cropWidth), scaled(s.nativeH, s.outer * s.cropHeight),
                 2, 4);
            maps("the warp's focus maps", scaled(s.nativeW, s.focus), scaled(s.nativeH, s.focusHeight), 2, 4);
            maps("the warp's focus at the eye's density", scaled(o.eyeW, s.focusFraction), scaled(o.eyeH, s.focusY), 2,
                 4);
            maps("the warp's tone", (o.eyeW + 1) / 2, (o.eyeH + 1) / 2, 4, 1);
        }
    }
    if (s.focusLayer)  // both eyes' focus views side by side, at the size the game renders them
        add("the focus layer", 2 * scaled(s.nativeW, s.focus), scaled(s.nativeH, s.focusHeight), true);
    add("the layer's menu", s.panelW, s.panelH, false);
    add("the layer's overlay", s.osdW, s.osdH, false);
    return out;
}

// The stage 1a estimate this replaces, for the tests' control: 2.2 x the stand-ins of both recommended eyes.
inline uint64_t old_estimate(const SessionShape& s) {
    return (uint64_t)(2.2 * s.images * 4.0 * 2.0 * s.nativeW * s.nativeH);
}

// "the game's eye target 4332x2320 (a guess), ..." for the log.
inline std::string plan_text(const std::vector<ChainPlan>& chains) {
    std::string text;
    for (const ChainPlan& c : chains) {
        char one[160];
        std::snprintf(one, sizeof(one), "%s%s %ux%u x%u (%.0f MB%s)", text.empty() ? "" : ", ", c.what.c_str(), c.w,
                      c.h, c.images, (double)c.bytes() / 1e6, c.guess ? ", a guess" : "");
        text += one;
    }
    return text;
}

// How many stand-ins a swapchain gets: two (the one shown and the one being made), one for a static image, and one while
// memory is short: then a stand-in is free again once copied, and the game waits for that.
inline int stand_ins_for(bool staticImage, bool memoryShort) {
    return staticImage || memoryShort ? 1 : 2;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
