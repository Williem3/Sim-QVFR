// Fixed output ([experiment] wmr_fixed_output; on by default on Windows Mixed Reality only): the layer's projection layer
// at exactly the runtime's recommended eye size from the first frame the game submits, the same size and chain every
// frame. WMR shows a projection view of any other size black, and drops the session when the frames move from the
// game's chain to ours (recon: layer/wmr-output-size). Pure math (tests/output_density_test.cpp); the layer holds the
// state (layer/fixed_output.cpp).
#pragma once

#include <cstdint>
#include <string_view>

#include "../xr.h"
#include "output_density.h"

namespace simqvfr {

// [experiment] wmr_fixed_output: unset (auto), 0 off, 1 on.
inline constexpr int kFixedOutputAuto = -1;

// Whether the runtime is Windows Mixed Reality, by its runtimeName ("Windows Mixed Reality Runtime").
inline bool runtime_is_wmr(std::string_view runtimeName) {
    return runtimeName.find("Windows Mixed Reality") != std::string_view::npos;
}

// Whether the output is fixed: forced by the key, or (unset) on Windows Mixed Reality only.
inline bool fixed_output_on(int setting, bool wmr) {
    return setting == 1 || (setting == kFixedOutputAuto && wmr);
}

// Whether fixed output will be on once the session is made, told before it (the game asks its view sizes first):
// fixed_output_on, unless focus_layer stays on (on WMR it goes off at xrCreateSession unless `focusLayerWmr`).
inline bool fixed_output_planned(int setting, bool wmr, bool focusLayer, bool focusLayerWmr) {
    const bool focusLayerKept = focusLayer && (!wmr || focusLayerWmr);
    return fixed_output_on(setting, wmr) && !focusLayerKept;
}

// The output chain's eye with a fixed output: the native eye itself (`nativeW` x `nativeH`), side by side, or in two
// slices where the D3D11 chain may (`slicesAllowed`) and two don't fit across the largest swapchain image. `fits`:
// the chain can be that size at all (else it is made as asked, and the runtime may refuse it: logged).
struct FixedOutputChain {
    uint32_t eyeW = 0, eyeH = 0;
    bool slices = false;
    bool fits = false;
};
inline FixedOutputChain fixed_output_chain(uint32_t nativeW, uint32_t nativeH, uint32_t maxSwapW, uint32_t maxSwapH,
                                           bool slicesAllowed) {
    FixedOutputChain c;
    c.eyeW = nativeW;
    c.eyeH = nativeH;
    c.slices = slicesAllowed && output_eyes_in_slices(nativeW, maxSwapW);
    const uint64_t across = c.slices ? nativeW : 2ull * nativeW;
    c.fits = nativeW && nativeH && across <= output_image_max(maxSwapW) && nativeH <= output_image_max(maxSwapH);
    return c;
}

// The rect eye `eye` goes out with: the whole recommended eye, from `eye` x the chain's eye across (side by side) or
// from the left of its slice.
inline XrRect2Di fixed_output_rect(uint32_t eye, uint32_t chainEyeW, bool slices, uint32_t nativeW, uint32_t nativeH) {
    const int32_t x = slices ? 0 : static_cast<int32_t>(eye * chainEyeW);
    return {{x, 0}, {static_cast<int32_t>(nativeW), static_cast<int32_t>(nativeH)}};
}

// A frame with nothing composed (no focus image yet, menus, loading): each eye's rect of the game's image (`game[e]`, as
// it submits it; 0 wide: its image's halves) drawn enlarged over the whole native eye of the output. src: u0, v0, du, dv
// of the game's `gameW` x `gameH` image; dst: x, y, w, h in the output (eye e from e x `chainEyeW`).
struct FixedUpscale {
    float src[2][4] = {};
    int dst[2][4] = {};
    XrRect2Di from[2] = {};  // the game's rects used
};
inline FixedUpscale fixed_output_upscale(uint32_t gameW, uint32_t gameH, const XrRect2Di (&game)[2], uint32_t chainEyeW,
                                         uint32_t nativeW, uint32_t nativeH) {
    FixedUpscale u;
    if (!gameW || !gameH) return u;
    for (int e = 0; e < 2; ++e) {
        XrRect2Di r = game[e];
        const bool inside = r.extent.width > 0 && r.extent.height > 0 && r.offset.x >= 0 && r.offset.y >= 0 &&
                            static_cast<uint64_t>(r.offset.x) + static_cast<uint64_t>(r.extent.width) <= gameW &&
                            static_cast<uint64_t>(r.offset.y) + static_cast<uint64_t>(r.extent.height) <= gameH;
        if (!inside)
            r = {{static_cast<int32_t>(e * (gameW / 2)), 0},
                 {static_cast<int32_t>(gameW / 2), static_cast<int32_t>(gameH)}};
        u.from[e] = r;
        u.src[e][0] = static_cast<float>(static_cast<double>(r.offset.x) / gameW);
        u.src[e][1] = static_cast<float>(static_cast<double>(r.offset.y) / gameH);
        u.src[e][2] = static_cast<float>(static_cast<double>(r.extent.width) / gameW);
        u.src[e][3] = static_cast<float>(static_cast<double>(r.extent.height) / gameH);
        u.dst[e][0] = e * static_cast<int>(chainEyeW);
        u.dst[e][1] = 0;
        u.dst[e][2] = static_cast<int>(nativeW);
        u.dst[e][3] = static_cast<int>(nativeH);
    }
    return u;
}

}  // namespace simqvfr
